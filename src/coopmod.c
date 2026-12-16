#include <stddef.h>
// CoopMod Schritt 2: Proxy-DLL fuer xaudio2_9redist.dll
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include <tlhelp32.h>

#define EXPECTED_TIMESTAMP 0x6383d7b6u
#define RVA_PLAYER_VTABLE  0x725160u
#define RVA_CON_PRINT      0x202300u   /* void Print(void* console, const char* msg) */
#define RVA_CON_OBJECT     0xC8DE50u
#define NUM_HOOKED_SLOTS   4
#define RVA_PLAYER_GLOBAL  0xF617D8u   /* gesetzt in vtable-Slot 3 */
#define PLAYER_SIZE        0x1D680
#define RVA_SPAWNOBJ_PTR   0xC9CE40u   /* Zeiger auf Konsolenbefehl spawnobj (0x140337C30) */
#define RVA_UPDATE_XFORM   0x331570u   /* void UpdateTransform(obj) */
#define RVA_EXEC_CMD       0x1B0830u   /* void ExecCmd(void* unused, const char* text, int flags, void* unused2) */
#define RVA_GAMEFLAGS_GET  0x2E98B0u   /* char* GetGameFlags(); +0x40 Bit3 = Cheats benutzt */
#define RVA_CHEAT_CVAR_PTR 0xD837D0u   /* Zeiger auf Cheat-Cvar; +8 Bit0 = Cheats an */
#define RVA_IAT_PUMPEVENTS 0x64B500u
#define RVA_IAT_POLLEVENT  0x64B5A8u
#define RVA_CALL_LEVELCHG  0x2E5A39u   /* call 0x2E76B0 (Level abbauen + InitializeGameLevel) */
#define RVA_LEVELCHG       0x2E76B0u
#define RVA_CALL_RESTART   0x344BA9u   /* call 0x2EC5E0 (Neustart-Ablauf) */
#define RVA_RESTART        0x2EC5E0u
#define RVA_CALL_LOADOBJ_1 0x2E8068u   /* call InitializeLevel/Objekte laden (0x320D30) aus InitializeGameLevel */
#define RVA_CALL_LOADOBJ_2 0x2EC7FCu   /* call InitializeLevel aus 0x2EC5E0 (Neustart nach Tod?) */
#define RVA_INITLEVEL      0x320D30u
#define RVA_CALL_RENDERSKIN 0x4A0980u  /* call RenderSkinned(renderer, obj, r8, animComp) fuer den Spieler */
#define RVA_RENDERSKIN     0x497350u
#define RVA_PLAYANIM       0x2C5E20u   /* PlayAnim(comp, id, float blend, int flags, char) */
#define RVA_SKINUPDATE     0x2C7180u   /* Knochen + Skin-Matrizen (comp+0x180, Weltraum) berechnen */
#define RVA_SKINSLOT_ALLOC 0x2CA4C0u   /* Skin-Slot-ID vergeben (Pool, 0, &id16) -> comp+0x198 */
#define RVA_SKINSLOT_POOL  0xD8B668u
#define RVA_SKINSLOT_DATA  0xD8B6A8u
#define RVA_CALL_AITICK    0x358C86u   /* call KI-Figur-Tick 0x140356020(actor) im Job-Callback */
#define RVA_AITICK         0x356020u
#define RVA_CALL_JOBS      0x2E6A3Au   /* call Animations-Jobs (0x140329F90) im Spiel-Frame */
#define RVA_JOBS           0x329F90u
#define RVA_ANIMEVAL       0x2C3CA0u   /* AnimEvaluate(comp) -> Knochen comp+0xC0 (Anzahl +0xC8, 0x180 Bytes je Knochen) */
#define RVA_FACTORY_PTR    0xC9CE50u   /* Zeiger auf Objekt-Fabrik (0x140331490), von spawnobj genutzt */

static FILE* g_log;
static uintptr_t g_base;
static volatile void* g_player;
static volatile LONG g_announced;
void* g_orig[NUM_HOOKED_SLOTS];

static int g_dlog;
static int g_teddy_names = 1, g_head_names = 1;   /* coopmod.ini teddy_namen / kopf_namen */
static void logf_(const char* fmt, ...) {
    if (!g_log) return;
    if (!g_dlog) {   /* laufende Test- und Statusausgaben nur im Diagnose-Log */
        static const char* noisy[] = { "DIAG", "WDIAG", "GOVI", "Drehung", "Matrix-Drehsinn", "Gegnerposition", "Partner-Slot", "Render-Hook",
            "Fallen vom Host", "Schuss an Partner", "Geister-Geschoss", "Nahes Modell", "Figur #", "Waffenmodell", "Schattenschuss",
            "Eigener Statuenschuss", "Statuenschuss vom Host", "Geschoss eines fremden", "Gegner nachgetoetet", "Ich: ", "Textflaeche", "Objektzustand" };
        for (size_t i = 0; i < sizeof noisy / sizeof *noisy; i++) if (!strncmp(fmt, noisy[i], strlen(noisy[i]))) return;
    }
    SYSTEMTIME t; GetLocalTime(&t);
    fprintf(g_log, "[%02d:%02d:%02d.%03d] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list ap; va_start(ap, fmt); vfprintf(g_log, fmt, ap); va_end(ap);
    fputc('\n', g_log); fflush(g_log);
}

static void con_print(const char* msg) {
    typedef void (*print_t)(void*, const char*);
    ((print_t)(g_base + RVA_CON_PRINT))((void*)(g_base + RVA_CON_OBJECT), msg);
}

// Wird im Spiel-Thread aufgerufen, bevor eine virtuelle Methode des Spielers laeuft.
void coop_on_player(void* self, int slot) {
    if (slot == 0) return;      // Slot 0 = Klasseninfo
    if (slot == 1) {            // Slot 1 = Destruktor
        if (g_player == self) g_player = NULL;
        return;
    }
    if (g_player != self) {
        g_player = self;
        logf_("Spielerobjekt gefunden: %p (Slot %d)", self, slot);
    }
}

// Thunks: sichern Argumente, rufen coop_on_player(this, slot), springen ins Original.
#define THUNK(n) \
"  .globl thunk" #n "\n thunk" #n ":\n" \
"  push %rcx\n push %rdx\n push %r8\n push %r9\n" \
"  sub $0x68, %rsp\n" \
"  movdqu %xmm0, 0x20(%rsp)\n movdqu %xmm1, 0x30(%rsp)\n movdqu %xmm2, 0x40(%rsp)\n movdqu %xmm3, 0x50(%rsp)\n" \
"  mov $" #n ", %edx\n call coop_on_player\n" \
"  movdqu 0x20(%rsp), %xmm0\n movdqu 0x30(%rsp), %xmm1\n movdqu 0x40(%rsp), %xmm2\n movdqu 0x50(%rsp), %xmm3\n" \
"  add $0x68, %rsp\n" \
"  pop %r9\n pop %r8\n pop %rdx\n pop %rcx\n" \
"  jmp *g_orig+" #n "*8(%rip)\n"
__asm__(".text\n" THUNK(0) THUNK(1) THUNK(2) THUNK(3));
extern void thunk0(void), thunk1(void), thunk2(void), thunk3(void);

/* Level-Umbau (Wechsel, Teleport, Tod, Laden): Geist VOR dem Abbau der Welt verwerfen.
   Gehookte call-Stellen: 0 = Levelwechsel-Ablauf (0x2E76B0), 1 = Neustart-Ablauf (0x2EC5E0),
   2/3 = Objekte laden (0x320D30). */
void* g_orig_lvl[4];
void coop_on_level_init(int site);
#define LVL_THUNK(n) \
"  .globl thunk_lvl" #n "\n thunk_lvl" #n ":\n" \
"  push %rcx\n push %rdx\n push %r8\n push %r9\n sub $0x68, %rsp\n" \
"  movdqu %xmm0, 0x20(%rsp)\n movdqu %xmm1, 0x30(%rsp)\n movdqu %xmm2, 0x40(%rsp)\n movdqu %xmm3, 0x50(%rsp)\n" \
"  mov $" #n ", %ecx\n call coop_on_level_init\n" \
"  movdqu 0x20(%rsp), %xmm0\n movdqu 0x30(%rsp), %xmm1\n movdqu 0x40(%rsp), %xmm2\n movdqu 0x50(%rsp), %xmm3\n" \
"  add $0x68, %rsp\n pop %r9\n pop %r8\n pop %rdx\n pop %rcx\n" \
"  jmp *g_orig_lvl+" #n "*8(%rip)\n"
__asm__(".text\n" LVL_THUNK(0) LVL_THUNK(1) LVL_THUNK(2) LVL_THUNK(3));
extern void thunk_lvl0(void), thunk_lvl1(void), thunk_lvl2(void), thunk_lvl3(void);

static int readable(const void* p, size_t n) {
    uintptr_t a = (uintptr_t)p, e = a + n;
    while (a < e) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((void*)a, &mbi, sizeof mbi)) return 0;
        if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return 0;
        a = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    }
    return 1;
}

// Spieler-Layout (ermittelt aus Messung v3): Blickwinkel +0x18 (Radiant), Position +0x20/+0x24/+0x28 (x, y=oben, z)
typedef struct { float yaw; float pad; float x, y, z; } player_xform_t;
#define OFF_YAW 0x18
#define OFF_ANIMCOMP 0x368   /* Animations-Komponente Koerper */

// ---------------- Netzwerk ----------------
#define COOP_MAGIC 0x504F4F43u /* "COOP" */
#define COOP_VERSION 21
/* zuverlaessige Ereignisse (z. B. Gegnerschaden), werden bis zur Bestaetigung wiederholt */
typedef struct { uint32_t id, level, vt; float sx, sy, sz, amount; int32_t hit[3]; uint32_t kind; } coop_ev_t;   /* kind 0 = Gegnerschaden, 1 = Speicherstand-Eintrag, 2 = Objekt entfernt (Pickup) */   /* hit = Trefferart +0x364/+0x368/+0x36C */
/* Gegnerzustand: nur Gegner, die der Absender "besitzt" (sein Spieler ist naeher) */
typedef struct { uint32_t vt; int16_t sx, sy, sz; uint16_t aseq; float x, y, z, yaw; int16_t anim; uint8_t aloop, aforce; float ablend; } coop_act_t;
#define ACT_PER_PK 24
#define EV_PER_PK 8
typedef struct {
    uint32_t magic; uint16_t version; uint16_t type; uint32_t seq;
    uint32_t level_id;            /* noch ungenutzt */
    float x, y, z, yaw;
    uint8_t has_player; uint8_t pad[3];   /* pad[0..1]: Sektor des Spielers (+0xD4), fuer den Teleport zum Partner */
    int32_t anim_id; float anim_frame;
    uint8_t wvis, wpad[3]; uint32_t whash[4]; char name[16]; float wspin[2]; float wcharge[2];   /* wspin: Drehwinkel der Violator-Klingen */   /* Handwaffen: sichtbar (Bit je Hand), Modellkennung */
    uint32_t ev_ack; uint8_t ev_n; uint8_t act_n; uint8_t ev_pad[2];
    uint32_t sess;                /* Zufallskennung der Spielsitzung: neu gestartetes Spiel -> Ereigniszaehler neu abgleichen */
    coop_ev_t ev[EV_PER_PK];
    coop_act_t act[ACT_PER_PK];
    uint16_t pose_n; uint16_t pose_pad;   /* Koerperhaltung: pose_n Eintraege a 7 int16 (Quaternion*32767, Position relativ*8) */
    int16_t pose[128 * 7];               /* gesendet werden nur pose_n*7 Werte */
} coop_packet_t;
#define PK_HEADER_SIZE ((int)offsetof(coop_packet_t, pose))

static SOCKET g_sock = INVALID_SOCKET;
static int g_is_host;
static struct sockaddr_in g_peer; static int g_have_peer;
/* ---- Steam-Verbindung (coopmod.ini verbindung=steam): Pakete ueber SteamNetworkingMessages (Steam-Relay, keine Portfreigabe).
   Partner per steam_partner = Anzeigename eines Steam-Freundes oder SteamID64. Flache API aus steam_api64.dll des Spiels. ---- */
static int g_steam, g_steam_ready; static char g_steam_partner[64]; static int g_mode_auto;
static void* g_snm; static unsigned char g_sid[136]; static uint64_t g_steam_me, g_steam_peer;
typedef void* (*sget_t)(void);
typedef int (*snm_send_t)(void* self, const void* id, const void* data, uint32_t n, int flags, int ch);
typedef int (*snm_recv_t)(void* self, int ch, void** msgs, int max);
typedef int (*snm_accept_t)(void* self, const void* id);
typedef void (*snm_rel_t)(void* msg);
static snm_send_t p_snm_send; static snm_recv_t p_snm_recv; static snm_accept_t p_snm_accept; static snm_rel_t p_snm_rel;
static void logf_(const char* fmt, ...);
/* Einladen/Beitreten ueber die Steam-Freundesliste: Der Host setzt Rich Presence "connect" = "+coopmod_host <SteamID>".
   Freunde koennen dann ueber Steam "Spiel beitreten" bzw. werden per "Zum Spielen einladen" eingeladen. Beim Annehmen ruft Steam
   GameRichPresenceJoinRequested_t (337) im laufenden Spiel auf oder startet das Spiel mit dieser Befehlszeile.
   Der Host nimmt die Sitzung des Gastes ueber SteamNetworkingMessagesSessionRequest_t (1251) an. */
typedef struct { void** vt; uint8_t flags; int id; } steam_cb_t;
static steam_cb_t g_cb_join, g_cb_sess;
static volatile uint64_t g_steam_join_req, g_steam_sess_req;
static void __fastcall cb_run3(steam_cb_t* self, void* p, int io, uint64_t call);
static void __fastcall cb_run1(steam_cb_t* self, void* p) {
    if (!p) return;
    if (self->id == 337) { uint64_t id = *(uint64_t*)p; const char* c = (const char*)p + 8; const char* k = strstr(c, "+coopmod_host ");
        if (k) id = _strtoui64(k + 14, NULL, 10); g_steam_join_req = id; }
    else if (self->id == 1251) { const unsigned char* idn = (const unsigned char*)p; if (*(int*)idn == 16) g_steam_sess_req = *(uint64_t*)(idn + 8); }
}
static void __fastcall cb_run3(steam_cb_t* self, void* p, int io, uint64_t call) { cb_run1(self, p); }
static int __fastcall cb_size_join(steam_cb_t* self) { return self->id == 337 ? 8 + 256 : 136; }
static void* g_cb_vt[3] = { (void*)cb_run3, (void*)cb_run1, (void*)cb_size_join };   /* MSVC-Reihenfolge: Run(3 Arg.), Run(1 Arg.), Groesse */
static HMODULE g_sapi_h; static void* g_sfr;
static void steam_set_peer(uint64_t peer, int host, const char* why) {
    memset(g_sid, 0, sizeof g_sid); *(int*)g_sid = 16; *(int*)(g_sid + 4) = 8; *(uint64_t*)(g_sid + 8) = peer;
    g_steam_peer = peer; if (host != g_is_host) logf_("Steam: Rolle jetzt %s", host ? "HOST" : "GAST");
    g_is_host = host; g_have_peer = 1;
    p_snm_accept(g_snm, g_sid);
    const char* (*fname)(void*, uint64_t) = (const char* (*)(void*, uint64_t))GetProcAddress(g_sapi_h, "SteamAPI_ISteamFriends_GetFriendPersonaName");
    logf_("Steam: %s %s", why, fname && g_sfr ? fname(g_sfr, peer) : "?");
}
static void steam_poll(void) {   /* Beitrittswunsch / Sitzungsanfrage aus den Rueckrufen umsetzen */
    uint64_t j = g_steam_join_req, r = g_steam_sess_req;
    if (j && j != g_steam_me) { g_steam_join_req = 0;
        void (*clr)(void*) = (void (*)(void*))GetProcAddress(g_sapi_h, "SteamAPI_ISteamFriends_ClearRichPresence"); if (clr) clr(g_sfr);
        steam_set_peer(j, 0, "trete bei bei"); }
    if (r) { g_steam_sess_req = 0;
        if (!g_steam_peer || g_steam_peer == r) steam_set_peer(r, g_steam_peer ? g_is_host : 1, "Mitspieler verbunden:"); }
}
static int steam_init(void) {
    static ULONGLONG next; ULONGLONG now = GetTickCount64();
    if (now < next) return 0; next = now + 1000;
    HMODULE h = GetModuleHandleA("steam_api64.dll"); if (!h) return 0;
    sget_t g_msgs = (sget_t)GetProcAddress(h, "SteamAPI_SteamNetworkingMessages_v002"), g_fr = (sget_t)GetProcAddress(h, "SteamAPI_SteamFriends_v017"),
           g_us = (sget_t)GetProcAddress(h, "SteamAPI_SteamUser_v021"), g_ut = (sget_t)GetProcAddress(h, "SteamAPI_SteamNetworkingUtils_v003");
    p_snm_send = (snm_send_t)GetProcAddress(h, "SteamAPI_ISteamNetworkingMessages_SendMessageToUser");
    p_snm_recv = (snm_recv_t)GetProcAddress(h, "SteamAPI_ISteamNetworkingMessages_ReceiveMessagesOnChannel");
    p_snm_accept = (snm_accept_t)GetProcAddress(h, "SteamAPI_ISteamNetworkingMessages_AcceptSessionWithUser");
    p_snm_rel = (snm_rel_t)GetProcAddress(h, "SteamAPI_SteamNetworkingMessage_t_Release");
    void (*reg)(void*, int) = (void (*)(void*, int))GetProcAddress(h, "SteamAPI_RegisterCallback");
    int (*setrp)(void*, const char*, const char*) = (int (*)(void*, const char*, const char*))GetProcAddress(h, "SteamAPI_ISteamFriends_SetRichPresence");
    if (!g_msgs || !g_fr || !g_us || !p_snm_send || !p_snm_recv || !p_snm_accept || !p_snm_rel || !reg || !setrp) { static int t; if (!t++) logf_("Steam: Funktionen fehlen in steam_api64.dll."); return 0; }
    void* snm = g_msgs(); void* fr = g_fr(); void* us = g_us();
    if (!snm || !fr || !us) return 0;   /* Steam noch nicht gestartet */
    g_sapi_h = h; g_sfr = fr; g_snm = snm;
    g_steam_me = ((uint64_t (*)(void*))GetProcAddress(h, "SteamAPI_ISteamUser_GetSteamID"))(us);
    const char* myname = ((const char* (*)(void*))GetProcAddress(h, "SteamAPI_ISteamFriends_GetPersonaName"))(fr);
    if (g_ut) { void* ut = g_ut(); void (*relay)(void*) = (void (*)(void*))GetProcAddress(h, "SteamAPI_ISteamNetworkingUtils_InitRelayNetworkAccess"); if (ut && relay) relay(ut); }
    g_cb_join.vt = g_cb_vt; g_cb_join.id = 337; reg(&g_cb_join, 337);
    g_cb_sess.vt = g_cb_vt; g_cb_sess.id = 1251; reg(&g_cb_sess, 1251);
    g_steam_ready = 1;
    logf_("Steam bereit: angemeldet als %s", myname ? myname : "?");
    /* fester Partner aus der ini (optional) */
    const char* pn = g_steam_partner; uint64_t peer = 0;
    if (pn[0]) {
        int digits = strlen(pn) >= 15; for (const char* c = pn; *c; c++) if (*c < '0' || *c > '9') digits = 0;
        if (digits) peer = _strtoui64(pn, NULL, 10);
        else if (myname && !_stricmp(myname, pn)) peer = g_steam_me;
        else {
            int (*cnt)(void*, int) = (int (*)(void*, int))GetProcAddress(h, "SteamAPI_ISteamFriends_GetFriendCount");
            uint64_t (*byi)(void*, int, int) = (uint64_t (*)(void*, int, int))GetProcAddress(h, "SteamAPI_ISteamFriends_GetFriendByIndex");
            const char* (*fname)(void*, uint64_t) = (const char* (*)(void*, uint64_t))GetProcAddress(h, "SteamAPI_ISteamFriends_GetFriendPersonaName");
            int n = cnt ? cnt(fr, 4) : 0;
            for (int i = 0; i < n && !peer && byi && fname; i++) { uint64_t id = byi(fr, i, 4); const char* nm = fname(fr, id); if (nm && !_stricmp(nm, pn)) peer = id; }
            if (!peer) logf_("Steam: Freund \"%s\" nicht gefunden, nutze Einladung ueber Steam.", pn);
        }
        if (peer) { int host = peer == g_steam_me ? g_is_host : g_steam_me < peer; steam_set_peer(peer, host, "fester Partner aus coopmod.ini:"); return 1; }
    }
    /* Beitritt per Befehlszeile (Spiel wurde ueber eine Steam-Einladung gestartet) */
    const char* cl = GetCommandLineA(); const char* k = cl ? strstr(cl, "+coopmod_host ") : NULL;
    if (k) { uint64_t id = _strtoui64(k + 14, NULL, 10); if (id && id != g_steam_me) { steam_set_peer(id, 0, "trete bei (Einladung) bei"); return 1; } }
    /* sonst Gastgeber: Beitreten/Einladen ueber die Freundesliste erlauben */
    char con[64]; snprintf(con, sizeof con, "+coopmod_host %llu", (unsigned long long)g_steam_me);
    setrp(fr, "connect", con); setrp(fr, "status", "Shadow Man Koop - wartet auf Mitspieler");
    g_is_host = 1;
    logf_("Steam: warte auf Mitspieler. Lade einen Freund ueber Steam ein (Umschalt+Tab, Freund, Zum Spielen einladen).");
    return 1;
}
static void net_send(const void* buf, int len) {
    if (g_steam) {
        if (!g_steam_ready || !g_steam_peer) return;
        p_snm_send(g_snm, g_sid, buf, (uint32_t)len, 1 | 32, 0);   /* unzuverlaessig, ohne Nagle, Sitzung automatisch neu */
        return;
    }
    sendto(g_sock, (const char*)buf, len, 0, (struct sockaddr*)&g_peer, sizeof g_peer);
}
static int net_recv(void* buf, int max, struct sockaddr_in* from, int* fl) {
    if (g_steam) {
        if (!g_steam_ready && !steam_init()) return -1;
        steam_poll();
        if (!g_steam_peer) {   /* noch kein Partner: anfragende Sitzungen kommen ueber den Rueckruf */
            void* m = NULL; if (p_snm_recv(g_snm, 0, &m, 1) == 1 && m) p_snm_rel(m);
            return -1;
        }
        static ULONGLONG acc; ULONGLONG now = GetTickCount64();
        if (now - acc > 1000) { acc = now; p_snm_accept(g_snm, g_sid); }
        for (;;) {
            void* m = NULL;
            if (p_snm_recv(g_snm, 0, &m, 1) < 1 || !m) return -1;
            const unsigned char* mm = (const unsigned char*)m;
            int n = *(int*)(mm + 8); const void* d = *(void* const*)mm;
            uint64_t sender = *(int*)(mm + 16) == 16 ? *(uint64_t*)(mm + 24) : 0;
            int ok = sender == g_steam_peer && n > 0 && d;
            if (ok) memcpy(buf, d, n > max ? max : n);
            p_snm_rel(m);
            if (ok) { memset(from, 0, sizeof *from); return n > max ? max : n; }
        }
    }
    return recvfrom(g_sock, (char*)buf, max, 0, (struct sockaddr*)from, fl);
}
static CRITICAL_SECTION g_pose_cs;
static int16_t g_mypose[128 * 7]; static size_t g_mypose_n; static ULONGLONG g_mypose_time;
static int16_t g_pose_prev[128 * 7], g_pose_cur[128 * 7]; static size_t g_pose_prev_n, g_pose_cur_n; static ULONGLONG g_pose_prev_t, g_pose_cur_t;
static void weapon_fill(coop_packet_t* pk);
static int g_tp_key = 0x77;
static volatile int g_hp_pct = 100; static int g_hp_key_dn = 0x78, g_hp_key_up = 0x79;   /* Gegner-Leben in Prozent, F9/F10 */
static char g_osd[64]; static ULONGLONG g_osd_until;
static char g_myname[16]; static int g_font_idx = -1, g_font_test;
static volatile size_t g_mypose_c8;
/* Andere Gestalt des Partners (Cheats wie "Play as Duppie"): Modell/Texturen der Gestalt laden (Tabelle 0x1406B7460, 0x18 je Gestalt:
   .msh, .skn, Texturordner; Byte 0x1406B7448 = keine Texturen) und beim Zeichnen des Partners Spieler+0x118/+0x110 kurz tauschen. */
static int g_alt_form = -1; static void* g_alt_skel; static void* g_alt_model; static void* g_alt_tex; static LONG g_alt_ep = -1;
static coop_packet_t g_remote; static ULONGLONG g_remote_time; static uint32_t g_recv_count, g_send_count;
static char g_dir[MAX_PATH];
static volatile int g_xtrace_req;
static volatile int g_variant = 0;   /* Diagnose anim_mode=4: Variante aus coopmod_variant.txt */
static int g_diag, g_trace, g_diag_actors;   /* g_dlog: ausfuehrliches Diagnose-Log (coopmod.ini diag_log=1) */
static float g_yaw_sign = 1.0f;
static int g_anim_mode = 2;          /* 0 = T-Pose-Objekt, 1 = eigene Animation spiegeln, 2 = Partner-Animation */
static volatile uint32_t g_local_level = 0xFFFFFFFF;   /* GameFlags+0x2C = Levelnummer (gesetzt in 0x140320D30) */
/* Ereignis-Ring (ausgehend) und Empfangsstand */
#define COOP_EV_RING 256
static CRITICAL_SECTION g_ev_cs;
static coop_ev_t g_ev_ring[COOP_EV_RING]; static uint32_t g_ev_next = 1, g_peer_ack = 0, g_ev_recv_last = 0;
static uint32_t g_my_sess, g_peer_sess; static int g_ev_resync;

static void dmgq_add(const coop_ev_t* e);
static void kill_add(const coop_ev_t* e);
static void save_ev_recv(const coop_ev_t* e);
static void node_ev_recv(const coop_ev_t* e);
static void rq_recv(const coop_ev_t* e);
static void evq_recv(const coop_ev_t* e);
static void plank_recv(const coop_ev_t* e);
static void orb_ev_recv(const coop_ev_t* e);
static void gq_recv(const coop_ev_t* e);
static void expl_ev_recv(const coop_ev_t* e);
static void push_ev_recv(const coop_ev_t* e);
struct trap_pk_s; static void trap_recv_raw(const void* pk, int len);
static void trap_send(void);
static int trap_statue_src(void* src);
typedef struct { float x, y, z; ULONGLONG t; } hshot_t;
static hshot_t g_hshot[16]; static volatile int g_hshot_w;
static void* g_traps_handle(int i);
static volatile int g_ntraps;
static volatile ULONGLONG g_traprx_time; static LONG g_statue_supp;
static void ev_push_raw(const coop_ev_t* src) {
    EnterCriticalSection(&g_ev_cs);
    coop_ev_t* e = &g_ev_ring[g_ev_next % COOP_EV_RING];
    *e = *src; e->id = g_ev_next++;
    LeaveCriticalSection(&g_ev_cs);
}
static void act_recv(const coop_act_t* a, int n);
static int act_collect(coop_act_t* out, int max);
static void ev_push(uint32_t vt, float sx, float sy, float sz, float amount, const int32_t* hit, int st) {
    EnterCriticalSection(&g_ev_cs);
    coop_ev_t* e = &g_ev_ring[g_ev_next % COOP_EV_RING];
    e->id = g_ev_next++; e->level = g_local_level; e->vt = vt; e->sx = sx; e->sy = sy; e->sz = sz; e->amount = amount; memcpy(e->hit, hit, 12); e->kind = ((uint32_t)(st & 0xFFFF) + 1u) << 8;   /* Zustand des Absenders nach dem Treffer, +1 */
    LeaveCriticalSection(&g_ev_cs);
}

static void open_log(const char* name) {
    char path[MAX_PATH]; snprintf(path, sizeof path, "%s%s", g_dir, name);
    g_log = fopen(path, "w");
}

static int read_local(player_xform_t* t) {
    char* p = *(char* volatile*)(g_base + RVA_PLAYER_GLOBAL);
    if (!p || !readable(p, 0x30)) return 0;
    memcpy(t, p + OFF_YAW, sizeof *t); return 1;
}

static int setup_net(void) {
    char ini[MAX_PATH], mode[32], ip[64]; snprintf(ini, sizeof ini, "%scoopmod.ini", g_dir);
    GetPrivateProfileStringA("coop", "mode", "auto", mode, sizeof mode, ini);
    GetPrivateProfileStringA("coop", "host_ip", "127.0.0.1", ip, sizeof ip, ini);
    GetPrivateProfileStringA("coop", "name", "", g_myname, sizeof g_myname, ini);
    { char v[32]; GetPrivateProfileStringA("coop", "verbindung", "ip", v, sizeof v, ini); g_steam = !_stricmp(v, "steam"); }
    GetPrivateProfileStringA("coop", "steam_partner", "", g_steam_partner, sizeof g_steam_partner, ini);
    g_mode_auto = !_stricmp(mode, "auto");
    g_teddy_names = (int)GetPrivateProfileIntA("coop", "teddy_namen", 1, ini); g_head_names = (int)GetPrivateProfileIntA("coop", "kopf_namen", 1, ini);
    g_tp_key = (int)GetPrivateProfileIntA("coop", "teleport_taste", 0x77, ini);   /* Standard F8 */
    g_hp_pct = (int)GetPrivateProfileIntA("coop", "gegner_leben", 100, ini); if (g_hp_pct < 25) g_hp_pct = 25; if (g_hp_pct > 500) g_hp_pct = 500;
    g_hp_key_dn = (int)GetPrivateProfileIntA("coop", "leben_taste_minus", 0x78, ini); g_hp_key_up = (int)GetPrivateProfileIntA("coop", "leben_taste_plus", 0x79, ini);
    g_font_idx = (int)GetPrivateProfileIntA("coop", "schrift", 1, ini); g_font_test = (int)GetPrivateProfileIntA("coop", "schrifttest", 0, ini);
    int port = GetPrivateProfileIntA("coop", "port", 27015 + 900, ini);
    g_diag = GetPrivateProfileIntA("coop", "diag_dump", 0, ini);
    g_dlog = GetPrivateProfileIntA("coop", "diag_log", 0, ini);
    { LARGE_INTEGER q; QueryPerformanceCounter(&q); g_my_sess = (uint32_t)(q.QuadPart ^ (q.QuadPart >> 32)) ^ (GetCurrentProcessId() * 2654435761u); if (!g_my_sess) g_my_sess = 1; }
    g_diag_actors = GetPrivateProfileIntA("coop", "diag_actors", 0, ini);
    g_trace = GetPrivateProfileIntA("coop", "diag_trace", 0, ini);
    g_anim_mode = GetPrivateProfileIntA("coop", "anim_mode", 2, ini);
    g_yaw_sign = GetPrivateProfileIntA("coop", "yaw_sign", 1, ini) < 0 ? -1.0f : 1.0f;
    InitializeCriticalSection(&g_pose_cs); InitializeCriticalSection(&g_ev_cs);
    WSADATA w; if (WSAStartup(MAKEWORD(2, 2), &w)) return 0;
    g_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in me = {0}; me.sin_family = AF_INET; me.sin_addr.s_addr = htonl(INADDR_ANY);
    if (!_stricmp(mode, "client")) g_is_host = 0;
    else {
        me.sin_port = htons((u_short)port);
        g_is_host = bind(g_sock, (struct sockaddr*)&me, sizeof me) == 0;
        if (!g_is_host && !_stricmp(mode, "host")) { open_log("coopmod_host.log"); logf_("Port %d belegt, Host nicht moeglich.", port); return 0; }
    }
    if (!g_is_host) {
        me.sin_port = 0; bind(g_sock, (struct sockaddr*)&me, sizeof me);
        g_peer.sin_family = AF_INET; g_peer.sin_port = htons((u_short)port);
        inet_pton(AF_INET, ip, &g_peer.sin_addr); g_have_peer = !g_steam;
    }
    u_long nb = 1; ioctlsocket(g_sock, FIONBIO, &nb);
    open_log(g_is_host ? "coopmod_host.log" : "coopmod_gast.log");
    if (g_steam) logf_("CoopMod gestartet als %s, Verbindung ueber Steam, Partner \"%s\"", g_is_host ? "HOST" : "GAST", g_steam_partner);
    else logf_("CoopMod Schritt 3e gestartet als %s (Modus %s, Port %d%s%s)", g_is_host ? "HOST" : "GAST", mode, port,
          g_is_host ? "" : ", Host ", g_is_host ? "" : ip);
    return 1;
}

static void net_pump(void) {
    coop_packet_t pk; struct sockaddr_in from; int fl = sizeof from;
    for (;;) {
        int n = net_recv(&pk, sizeof pk, &from, &fl);
        if (n < 12) break;
        if (pk.magic != COOP_MAGIC || pk.version != COOP_VERSION) continue;
        if (pk.type == 1) { if (!g_is_host) trap_recv_raw(&pk, n); continue; }
        if (n < PK_HEADER_SIZE) continue;
        if (pk.pose_n > 128 || n < PK_HEADER_SIZE + pk.pose_n * 14) pk.pose_n = 0;
        if (pk.ev_n > EV_PER_PK) pk.ev_n = 0;
        EnterCriticalSection(&g_ev_cs);
        if (pk.sess != g_peer_sess) {   /* Partner neu gestartet (oder erstes Paket): Ereigniszaehler neu abgleichen */
            if (g_peer_sess) logf_("Partner-Spiel wurde neu gestartet, Ereignisse werden neu abgeglichen.");
            g_peer_sess = pk.sess; g_ev_resync = 1; g_ev_recv_last = 0;
        }
        if (g_ev_resync && pk.ev_n > 0) { g_ev_recv_last = pk.ev[0].id - 1; g_ev_resync = 0; }
        for (int i = 0; i < pk.ev_n; i++)
            if (pk.ev[i].id == g_ev_recv_last + 1) {
                g_ev_recv_last++;
                if (pk.ev[i].kind == 1) save_ev_recv(&pk.ev[i]);
                else if (pk.ev[i].kind == 2) node_ev_recv(&pk.ev[i]);
                else if (pk.ev[i].kind == 3 || pk.ev[i].kind == 4 || pk.ev[i].kind == 9 || pk.ev[i].kind == 10 || pk.ev[i].kind == 12 || pk.ev[i].kind == 13) rq_recv(&pk.ev[i]);
                else if (pk.ev[i].kind == 11) evq_recv(&pk.ev[i]);
                else if (pk.ev[i].kind == 14) { if (pk.ev[i].level == g_local_level) plank_recv(&pk.ev[i]); }
                else if (pk.ev[i].kind == 5) { if (pk.ev[i].level == g_local_level) orb_ev_recv(&pk.ev[i]); }
                else if (pk.ev[i].kind == 6) { if (pk.ev[i].level == g_local_level) gq_recv(&pk.ev[i]); }
                else if (pk.ev[i].kind == 7) { if (pk.ev[i].level == g_local_level) expl_ev_recv(&pk.ev[i]); }
                else if (pk.ev[i].kind == 8) { if (pk.ev[i].level == g_local_level) push_ev_recv(&pk.ev[i]); }
                else {
                    if ((pk.ev[i].kind >> 8) == 1) kill_add(&pk.ev[i]);   /* Zustand 0 = endgueltig tot */
                    if (pk.ev[i].level == g_local_level) dmgq_add(&pk.ev[i]);
                }
            }
        if (pk.ev_ack > g_peer_ack && pk.ev_ack < g_ev_next) g_peer_ack = pk.ev_ack;
        LeaveCriticalSection(&g_ev_cs);
        if (pk.act_n <= ACT_PER_PK && pk.level_id == g_local_level) act_recv(pk.act, pk.act_n);
        if (!g_steam && g_is_host && !g_have_peer) {
            char a[64]; inet_ntop(AF_INET, &from.sin_addr, a, sizeof a);
            logf_("Gast verbunden von %s:%d", a, ntohs(from.sin_port));
        }
        if (g_is_host && !g_steam) { g_peer = from; g_have_peer = 1; }
        if (!g_remote_time && !g_is_host) logf_("Verbindung zum Host steht.");
        EnterCriticalSection(&g_pose_cs);
        if (pk.pose_n) {   /* letzte zwei Haltungen fuer Interpolation merken */
            memcpy(g_pose_prev, g_pose_cur, sizeof g_pose_prev); g_pose_prev_n = g_pose_cur_n; g_pose_prev_t = g_pose_cur_t;
            memcpy(g_pose_cur, pk.pose, pk.pose_n * 14); g_pose_cur_n = pk.pose_n; g_pose_cur_t = GetTickCount64();
        }
        memcpy(&g_remote, &pk, PK_HEADER_SIZE + pk.pose_n * 14);
        LeaveCriticalSection(&g_pose_cs);
        g_remote_time = GetTickCount64(); g_recv_count++;
    }
    if (g_have_peer) {
        player_xform_t t; memset(&pk, 0, sizeof pk);
        pk.magic = COOP_MAGIC; pk.version = COOP_VERSION; pk.seq = ++g_send_count; pk.level_id = g_local_level;
        EnterCriticalSection(&g_ev_cs);
        if (g_ev_next - 1 - g_peer_ack > COOP_EV_RING - 8) g_peer_ack = g_ev_next - 1 - (COOP_EV_RING - 8);
        for (uint32_t id = g_peer_ack + 1; id < g_ev_next && pk.ev_n < EV_PER_PK; id++) pk.ev[pk.ev_n++] = g_ev_ring[id % COOP_EV_RING];
        pk.ev_ack = g_ev_recv_last;
        pk.sess = g_my_sess;
        LeaveCriticalSection(&g_ev_cs);
        pk.act_n = (uint8_t)act_collect(pk.act, ACT_PER_PK);
        if (read_local(&t)) {
            pk.has_player = 1; pk.x = t.x; pk.y = t.y; pk.z = t.z; pk.yaw = t.yaw;
            char* p = *(char* volatile*)(g_base + RVA_PLAYER_GLOBAL);
            pk.anim_id = *(int32_t*)(p + OFF_ANIMCOMP + 0x50); pk.anim_frame = *(float*)(p + OFF_ANIMCOMP);
            { uint16_t sec = (uint16_t)*(int32_t*)(p + 0xD4); memcpy(pk.pad, &sec, 2); }
            pk.pad[2] = (uint8_t)*(int32_t*)(p + 0x1D184);   /* Gestalt (0 Shadow Man, 1 Mike, 3 Duppie ... Cheats) */
            weapon_fill(&pk);
            if (g_myname[0]) memcpy(pk.name, g_myname, sizeof pk.name); else strcpy(pk.name, g_is_host ? "Host" : "Gast");
            pk.name[15] = 0;
            EnterCriticalSection(&g_pose_cs);
            if (GetTickCount64() - g_mypose_time < 500 && g_mypose_n <= 128) {
                pk.pose_n = (uint16_t)g_mypose_n; pk.pose_pad = (uint16_t)g_mypose_c8; memcpy(pk.pose, g_mypose, g_mypose_n * 14);
            }
            LeaveCriticalSection(&g_pose_cs);
        }
        net_send(&pk, PK_HEADER_SIZE + pk.pose_n * 14);
        trap_send();
    }
}


// ---------------- Geisterfigur ----------------
typedef void* (*fn4_t)(void*, void*, void*, void*);
static fn4_t g_orig_spawnobj, g_orig_factory;
static volatile LONG g_in_spawnobj;
static char* volatile g_ghost;
static char* volatile g_ghost_level_player;
static volatile LONG g_level_epoch;
static float g_sx, g_sy, g_sz, g_syaw; static int g_have_smooth; static ULONGLONG g_smooth_time;   /* Spielerobjekt zum Zeitpunkt des Spawns (Levelwechsel erkennen) */

static void* hook_factory(void* a, void* b, void* c, void* d) {
    void* r = g_orig_factory(a, b, c, d);
    if (g_in_spawnobj && r) {
        g_ghost = (char*)r;
        g_ghost_level_player = *(char* volatile*)(g_base + RVA_PLAYER_GLOBAL);
        logf_("Geisterfigur erzeugt: %p", r);
    }
    return r;
}
static void* hook_spawnobj(void* a, void* b, void* c, void* d) {
    g_in_spawnobj = 1;
    void* r = g_orig_spawnobj(a, b, c, d);
    g_in_spawnobj = 0;
    return r;
}

void coop_on_level_init(int site) {
    static const char* names[4] = { "Levelwechsel", "Neustart", "Objekte laden", "Objekte laden (Neustart)" };
    logf_("%s erkannt%s.", names[site & 3], g_ghost ? ": Partnerfigur verworfen, wird danach neu erzeugt" : "");
    g_ghost = NULL; g_have_smooth = 0;
    g_level_epoch++;
}

/* Sprungbrett in Reichweite (+-2 GB) des Spiels anlegen und den call umbiegen */
static int patch_call_near(uintptr_t call_site, void* target, void** orig_out) {
    unsigned char* c = (unsigned char*)call_site;
    if (c[0] != 0xE8 && c[0] != 0xE9) return 0;
    int32_t rel = *(int32_t*)(c + 1);
    *orig_out = (void*)(call_site + 5 + rel);
    unsigned char* tramp = NULL;
    for (uintptr_t a = (g_base - 0x10000000) & ~0xFFFFull; a > g_base - 0x70000000 && !tramp; a -= 0x10000)
        tramp = VirtualAlloc((void*)a, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    if (!tramp) return 0;
    tramp[0] = 0xFF; tramp[1] = 0x25; *(uint32_t*)(tramp + 2) = 0; *(void**)(tramp + 6) = target;  /* jmp [rip+0] */
    DWORD old; VirtualProtect(c, 5, PAGE_EXECUTE_READWRITE, &old);
    *(int32_t*)(c + 1) = (int32_t)((uintptr_t)tramp - (call_site + 5));
    VirtualProtect(c, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), c, 5);
    return 1;
}

/* Glaettung der Partnerposition (unabhaengig vom Darstellungsweg) */
static void update_smooth(void) {
    if (!g_remote.has_player || !g_remote_time || GetTickCount64() - g_remote_time > 3000 ||
        g_remote.level_id != g_local_level) { g_have_smooth = 0; return; }
    ULONGLONG now = GetTickCount64();
    float dt = g_have_smooth ? (now - g_smooth_time) / 1000.0f : 1.0f;
    g_smooth_time = now;
    float dx = g_remote.x - g_sx, dy = g_remote.y - g_sy, dz = g_remote.z - g_sz;
    if (!g_have_smooth || dx*dx + dy*dy + dz*dz > 600.0f*600.0f) {
        g_sx = g_remote.x; g_sy = g_remote.y; g_sz = g_remote.z; g_syaw = g_remote.yaw; g_have_smooth = 1;
    } else {
        float k = dt * 12.0f; if (k > 1) k = 1;
        g_sx += dx * k; g_sy += dy * k; g_sz += dz * k;
        float dyaw = g_remote.yaw - g_syaw;
        while (dyaw > 3.14159265f) dyaw -= 6.2831853f;
        while (dyaw < -3.14159265f) dyaw += 6.2831853f;
        g_syaw += dyaw * k;
    }
}

/* Einfache Geisterfigur (nur wenn anim_mode=0): an geglaettete Position setzen oder verstecken */
static void update_ghost(void) {
    update_smooth();
    char* g = g_ghost;
    if (!g) return;
    char* me = *(char* volatile*)(g_base + RVA_PLAYER_GLOBAL);
    if (me != g_ghost_level_player) { g_ghost = NULL; logf_("Levelwechsel: Geisterfigur verworfen"); return; }
    float* f = (float*)g;
    int show = g_have_smooth && g_anim_mode == 0;
    f[0x18 / 4] = g_syaw;
    for (int o = 0x20; o <= 0x38; o += 0xC) {
        f[o / 4] = g_sx; f[o / 4 + 1] = show ? g_sy : -100000.0f; f[o / 4 + 2] = g_sz;
    }
    ((void (*)(void*))(g_base + RVA_UPDATE_XFORM))(g);
}

// ---------------- Spiel-Thread (ueber SDL-Eventabfrage, einmal pro Frame) ----------------
typedef void (*pump_t)(void); typedef int (*poll_t)(void*);
static pump_t g_orig_pump; static poll_t g_orig_poll;
static ULONGLONG g_last_tick, g_player_since, g_last_spawn_try;
static char* g_tick_player;
static const char* GHOST_CMD = "spawnobj anims/mike/mike.msh anims/mike/textures";

static void spawn_ghost_nocheat(void) {
    typedef char* (*gf_t)(void); typedef void (*exec_t)(void*, const char*, int, void*, void*);
    char* flags = ((gf_t)(g_base + RVA_GAMEFLAGS_GET))();
    char* cvar = *(char**)(g_base + RVA_CHEAT_CVAR_PTR);
    unsigned char saved_flags = flags[0x40];
    uint32_t saved_cvar = cvar ? *(uint32_t*)(cvar + 8) : 0;
    if (cvar) *(uint32_t*)(cvar + 8) |= 1;      /* so tun, als waeren Cheats schon an -> keine Meldung */
    ((exec_t)(g_base + RVA_EXEC_CMD))(NULL, GHOST_CMD, 0, NULL, NULL);  /* 5. Argument muss NULL sein */
    flags[0x40] = saved_flags;                   /* Cheat-Markierung des Spielstands zuruecksetzen */
    if (cvar) *(uint32_t*)(cvar + 8) = saved_cvar;
}

/* Hauptmenue: Dort existiert auch eine Spielerfigur (Hintergrundszene) an fester Position. Dort nicht spawnen. */
static int in_main_menu(const char* me) {
    const float* f = (const float*)me;
    return fabsf(f[8] - 232.0f) < 2 && fabsf(f[9] - 13.9f) < 2 && fabsf(f[10] + 3469.1f) < 2;
}

/* ---------------- Animierter Partner: Spieler-Zeichenfunktion ein zweites Mal aufrufen ---------------- */
typedef void (*render_t)(void*, void*, void*, void*);
static render_t g_orig_render;

static char* g_pcomp;               /* eigene Kopie der Animations-Komponente fuer den Partner */
static char* g_pcomp_src;           /* von welchem Spielerobjekt kopiert */
static int32_t g_pcomp_anim = -1;
#define COMP_SIZE 0x1A0

static ULONGLONG g_player_since_g;   /* Zeitpunkt, seit dem das lokale Spielerobjekt stabil ist */
static int partner_visible(void) {
    if (GetTickCount64() - g_player_since_g < 2000) return 0;
    return g_remote.has_player && g_remote_time && GetTickCount64() - g_remote_time < 3000 &&
           g_remote.level_id == g_local_level && g_have_smooth;
}

static char* get_partner_comp(char* player) {
    char* src = player + OFF_ANIMCOMP;
    if (g_pcomp && g_pcomp_src == player) return g_pcomp;
    /* neu anlegen (auch nach Levelwechsel, da das Spielerobjekt neu erzeugt wird) */
    size_t nb = *(size_t*)(src + 0xC8);
    if (nb == 0 || nb > 512 || !*(char**)(src + 0xC0)) return NULL;
    if (!g_pcomp) g_pcomp = (char*)_aligned_malloc(COMP_SIZE, 16);
    static char* bones; static size_t bones_n;
    if (bones_n < nb) { if (bones) _aligned_free(bones); bones = (char*)_aligned_malloc(nb * 0x180, 16); bones_n = nb; }
    memcpy(g_pcomp, src, COMP_SIZE);
    memcpy(bones, *(char**)(src + 0xC0), nb * 0x180);
    *(char**)(g_pcomp + 0xC0) = bones;
    {   /* eigene Kopien der Arrays, in die die Skin-Berechnung schreibt (+0xF0, Anzahl +0xF8; +0x180, Anzahl +0x188) */
        static char *a_f0, *a_180; static size_t n_f0, n_180;
        size_t nf = *(size_t*)(src + 0xF8), ns = *(size_t*)(src + 0x188);
        if (nf > 1024 || ns > 1024) return NULL;
        if (n_f0 < nf) { if (a_f0) _aligned_free(a_f0); a_f0 = (char*)_aligned_malloc(nf * 0x40, 16); n_f0 = nf; }
        if (n_180 < ns) { if (a_180) _aligned_free(a_180); a_180 = (char*)_aligned_malloc(ns * 0x40, 16); n_180 = ns; }
        if (nf) { memcpy(a_f0, *(char**)(src + 0xF0), nf * 0x40); *(char**)(g_pcomp + 0xF0) = a_f0; }
        if (ns) { memcpy(a_180, *(char**)(src + 0x180), ns * 0x40); *(char**)(g_pcomp + 0x180) = a_180; }
    }
    g_pcomp_src = player; g_pcomp_anim = -1;
    logf_("Partner-Animation eingerichtet (%zu Knochen).", nb);
    return g_pcomp;
}

static void mat_mul(const float* a, const float* b, float* o) {
    float r[16];
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++)
        r[i*4+j] = a[i*4]*b[j] + a[i*4+1]*b[4+j] + a[i*4+2]*b[8+j] + a[i*4+3]*b[12+j];
    memcpy(o, r, sizeof r);
}
/* Inverse einer affinen Matrix (Zeilenvektoren, Translation in [12..14]) */
static void mat_inv_affine(const float* m, float* o) {
    float a=m[0],b=m[1],c=m[2],d=m[4],e=m[5],f=m[6],g=m[8],h=m[9],k=m[10];
    float A=e*k-f*h, B=-(d*k-f*g), C=d*h-e*g;
    float det=a*A+b*B+c*C; if (det > -1e-8f && det < 1e-8f) det = 1e-8f;
    float id=1.0f/det;
    float r[16]={0};
    r[0]=A*id; r[1]=-(b*k-c*h)*id; r[2]=(b*f-c*e)*id;
    r[4]=B*id; r[5]=(a*k-c*g)*id;  r[6]=-(a*f-c*d)*id;
    r[8]=C*id; r[9]=-(a*h-b*g)*id; r[10]=(a*e-b*d)*id;
    float tx=m[12],ty=m[13],tz=m[14];
    r[12]=-(tx*r[0]+ty*r[4]+tz*r[8]); r[13]=-(tx*r[1]+ty*r[5]+tz*r[9]); r[14]=-(tx*r[2]+ty*r[6]+tz*r[10]); r[15]=1;
    memcpy(o, r, sizeof r);
}

static volatile LONG g_rcalls, g_rdraws; static volatile ULONGLONG g_last_render_t;
/* ---- Skin-Slots: Die GPU liest pro Figur einen Slot (0x2000 Bytes, 128 Eintraege a 0x40) aus einem pro Bild
   gemappten Puffer (*RVA_SKINSLOT_DATA). Eintrag: Quaternion[4], Position[3], 0, Quaternion[4], Position[3], 0.
   Der Partner bekommt einen eigenen Slot, den wir direkt nach den Animations-Jobs des Spiels fuellen. ---- */
static uint16_t g_pslot;                 /* eigener Skin-Slot fuer den Partner */
static float g_pstream[128 * 16];        /* gleiche Daten fuer comp+0x180 der Partner-Zeichnung */
static size_t g_pstream_n;
static float g_ownpose[128 * 16]; static size_t g_ownpose_n;
static volatile ULONGLONG g_pready_frame, g_frame_counter;

static void qmul(const float* a, const float* b, float* o) {   /* (x,y,z,w) */
    float x = a[3]*b[0] + a[0]*b[3] + a[1]*b[2] - a[2]*b[1];
    float y = a[3]*b[1] - a[0]*b[2] + a[1]*b[3] + a[2]*b[0];
    float z = a[3]*b[2] + a[0]*b[1] - a[1]*b[0] + a[2]*b[3];
    float w = a[3]*b[3] - a[0]*b[0] - a[1]*b[1] - a[2]*b[2];
    o[0] = x; o[1] = y; o[2] = z; o[3] = w;
}
/* Eintrag von Spielerposition p auf Zielposition t verschieben und um dyaw um die Hochachse drehen */
static void xform_entry(const float* s, float* d, const float* p, const float* t, float dyaw) {
    float c = cosf(dyaw), sn = sinf(dyaw);
    float qy[4] = { 0, sinf(dyaw * 0.5f), 0, cosf(dyaw * 0.5f) };
    float tmp[16]; memcpy(tmp, s, sizeof tmp);
    for (int k = 0; k < 16; k += 8) {
        qmul(qy, s + k, tmp + k);
        float x = s[k+4] - p[0], y = s[k+5] - p[1], z = s[k+6] - p[2];
        tmp[k+4] = c * x + sn * z + t[0];
        tmp[k+5] = y + t[1];
        tmp[k+6] = -sn * x + c * z + t[2];
    }
    memcpy(d, tmp, sizeof tmp);
}

static void partner_set_anim(char* pc) {
        char* list = *(char**)(pc + 0x80);
        size_t nanims = list ? *(size_t*)(list + 0x10) : 0;
        if (g_remote.anim_id != g_pcomp_anim && g_remote.anim_id >= 0 && (size_t)g_remote.anim_id < nanims) {
            /* Animation ohne PlayAnim setzen (nachgebaut aus 0x1402C6102, ohne Ueberblendung und ohne
               Referenzzaehler-Objekte bei +0x58/+0x60, die der Kopie nicht gehoeren) */
            char* e = *(char**)(list + 8) + (size_t)g_remote.anim_id * 0x60;
            char* l98 = *(char**)(pc + 0x98);
            uint32_t bi = *(uint32_t*)(e + 0x40);
            if (l98 && bi < *(size_t*)(l98 + 0x10)) {
                char* dd = *(char**)(l98 + 8) + (size_t)bi * 0x38;
                *(uint32_t*)(pc + 0x78) &= ~0x1Du;
                *(char**)(pc + 0x88) = e;
                *(float*)(pc + 0x0) = 0; *(int32_t*)(pc + 0x8) = 0; *(float*)(pc + 0xC) = 0;
                *(int32_t*)(pc + 0x10) = *(int32_t*)(pc + 0x12C);
                *(uint8_t*)(pc + 0x14) = 1;
                *(int32_t*)(pc + 0x18) = *(int32_t*)(dd + 0x1C);
                *(int32_t*)(pc + 0x1C) = -1; *(int32_t*)(pc + 0x20) = 0;
                *(char**)(pc + 0x28) = dd; *(char**)(pc + 0x30) = list; *(char**)(pc + 0x38) = e; *(char**)(pc + 0x40) = l98;
                *(char**)(pc + 0x48) = *(char**)(pc + 0x120);
                *(int32_t*)(pc + 0x50) = g_remote.anim_id;
                g_pcomp_anim = g_remote.anim_id;
            }
        }
        if (g_pcomp_anim == g_remote.anim_id) {     /* Frame nur fuer die passende Animation, auf deren Laenge begrenzt (comp+0x18) */
            float fr = g_remote.anim_frame, maxf = (float)(*(int32_t*)(pc + 0x18) - 1);
            if (fr < 0) fr = 0;
            if (fr > maxf) fr = maxf > 0 ? maxf : 0;
            *(float*)pc = fr;
        }
}

typedef void (*sdraw_t)(void*, void*);
static sdraw_t g_orig_sdraw;
static void weapon_partner_free(void);
/* Wird direkt nach den Animations-Jobs des Spiels aufgerufen (Slot-Puffer ist dann gemappt) */
static void partner_skin_update(void) {
    g_frame_counter++;
    if (g_anim_mode != 2 && g_anim_mode != 3) return;
    char* player = *(char* volatile*)(g_base + RVA_PLAYER_GLOBAL);
    if (!player || !readable(player, 0x600) || in_main_menu(player)) return;
    char* buf = *(char**)(g_base + RVA_SKINSLOT_DATA);
    char* comp = player + OFF_ANIMCOMP;
    uint16_t ps = *(uint16_t*)(comp + 0x198);
    size_t n = *(size_t*)(comp + 0xC8) + *(size_t*)(comp + 0xE0);
    if (!buf || !ps || n == 0 || n > 128 || *(size_t*)(comp + 0x188) != n) return;
    if (!g_pslot) {
        uint16_t id = 0;
        ((void (*)(void*, void*, uint16_t*))(g_base + RVA_SKINSLOT_ALLOC))((void*)(g_base + RVA_SKINSLOT_POOL), NULL, &id);
        g_pslot = id;
        logf_("Partner-Skin-Slot %u (Spieler hat %u).", (unsigned)g_pslot, (unsigned)ps);
        if (!g_pslot) return;
    }
    float p[3] = { *(float*)(player + 0x20), *(float*)(player + 0x24), *(float*)(player + 0x28) };
    float* own = (float*)(buf + (size_t)(ps - 1) * 0x2000);
    float* dst = (float*)(buf + (size_t)(g_pslot - 1) * 0x2000);
    /* eigene Haltung quantisieren (zum Senden; im Selbsttest auch fuer die Kopie) */
    int16_t q[128 * 7];
    for (size_t i = 0; i < n; i++) {
        const float* e = own + i * 16; int16_t* o = q + i * 7;
        for (int k = 0; k < 4; k++) { float v = e[k] * 32767.0f; o[k] = (int16_t)(v > 32767 ? 32767 : v < -32767 ? -32767 : v); }
        for (int k = 0; k < 3; k++) { float v = (e[4 + k] - p[k]) * 8.0f; o[4 + k] = (int16_t)(v > 32767 ? 32767 : v < -32767 ? -32767 : v); }
    }
    EnterCriticalSection(&g_pose_cs);
    memcpy(g_mypose, q, n * 14); g_mypose_n = n; g_mypose_c8 = *(size_t*)(comp + 0xC8); g_mypose_time = GetTickCount64();
    LeaveCriticalSection(&g_pose_cs);
    memcpy(g_ownpose, own, n * 64); g_ownpose_n = n;
    if (g_anim_mode == 2 && !partner_visible()) return;
    float t[3];
    int16_t q0[128 * 7]; float alpha = 1;   /* q0 = vorherige Haltung, q = aktuelle; Mischung alpha */
    if (g_anim_mode == 3) { t[0] = p[0] + 150; t[1] = p[1]; t[2] = p[2]; memcpy(q0, q, n * 14); }
    else {
        t[0] = g_sx; t[1] = g_sy; t[2] = g_sz;
        EnterCriticalSection(&g_pose_cs);
        size_t rn = g_pose_cur_n, rp = g_pose_prev_n;
        ULONGLONG tc = g_pose_cur_t, tp = g_pose_prev_t;
        int altok = rn != n && rn > 0 && rn <= 128 && g_alt_model && g_alt_form == (int)g_remote.pad[2] && g_alt_ep == (LONG)g_level_epoch;
        if (altok) { n = rn; memcpy(q, g_pose_cur, n * 14); if (rp == n) memcpy(q0, g_pose_prev, n * 14); else memcpy(q0, q, n * 14); }
        else if (rn == n) { memcpy(q, g_pose_cur, n * 14); if (rp == n) memcpy(q0, g_pose_prev, n * 14); else memcpy(q0, q, n * 14); }
        LeaveCriticalSection(&g_pose_cs);
        if (rn != n) {
            static ULONGLONG tw; if (GetTickCount64() - tw > 5000) { tw = GetTickCount64(); logf_("Partner-Haltung: %zu Eintraege empfangen, hier %zu - nicht darstellbar.", rn, n); }
            return;
        }
        /* eine Paketlaenge verzoegert darstellen: zwischen vorheriger und aktueller Haltung mischen */
        if (rp == n && tc > tp) {
            float span = (float)(tc - tp); if (span > 200) span = 200;
            alpha = (float)(GetTickCount64() - tc) / span;
            if (alpha < 0) alpha = 0;
            if (alpha > 1) alpha = 1;
        }
    }
    float maxd = 0;
    for (size_t i = 0; i < n; i++) {
        const int16_t* o = q + i * 7; const int16_t* o0 = q0 + i * 7; float* d = g_pstream + i * 16;
        float qq[4], len = 0, dot = 0;
        for (int k = 0; k < 4; k++) dot += (float)o[k] * (float)o0[k];
        float s0 = dot < 0 ? -(1 - alpha) : (1 - alpha);   /* kuerzesten Weg nehmen */
        for (int k = 0; k < 4; k++) { qq[k] = (o0[k] * s0 + o[k] * alpha) / 32767.0f; len += qq[k] * qq[k]; }
        len = len > 1e-6f ? 1.0f / sqrtf(len) : 0;
        for (int k = 0; k < 4; k++) d[k] = qq[k] * len;
        for (int k = 0; k < 3; k++) d[4 + k] = (o0[4 + k] * (1 - alpha) + o[4 + k] * alpha) / 8.0f + t[k];
        d[7] = 0;
        memcpy(d + 8, d, 8 * sizeof(float));      /* zweites Paar = erstes Paar */
        if (i < g_ownpose_n) for (int k = 0; k < 7; k++) { float df = fabsf(own[i * 16 + k] - own[i * 16 + 8 + k]); if (df > maxd) maxd = df; }
        memcpy(dst + i * 16, d, 64);
    }
    g_pstream_n = n;
    g_pready_frame = g_frame_counter;
    weapon_partner_free();
    static ULONGLONG tlog; ULONGLONG now = GetTickCount64();
    if (now - tlog > 3000) {
        tlog = now;
        logf_("Partner-Slot gefuellt: %zu Eintraege, Pos0=(%.0f %.0f %.0f) Ziel=(%.0f %.0f %.0f), Paar1/2-Abweichung %.3f", n,
              g_pstream[4], g_pstream[5], g_pstream[6], t[0], t[1], t[2], maxd);
    }
}

/* ---- Handwaffen des Partners: unabhaengig von der eigenen Waffe zeichnen ---- */
static volatile int g_wown_vis[4]; static volatile uint32_t g_wown_hash[4]; static volatile ULONGLONG g_wown_t[4];
static char* g_hand_obj[2]; static long g_hand_ep[2]; static volatile float g_viol_spin[2];   /* Handwaffen-Objekte des eigenen Spielers (fuer den Partner-Violator) */
typedef struct { uint32_t h; int bone, relok; float rel[16]; char snap[0x300]; } wcache_t;
static wcache_t g_wcache[48]; static int g_nwcache;
typedef struct { void* mdl; uint32_t h; } mhash_t;
static mhash_t g_mhash[64]; static int g_nmhash;
static long g_wcache_ep = -1;
/* Gemerkte Waffenabbilder enthalten Zeiger auf Modelldaten des Levels. Nach einem Levelwechsel sind sie ungueltig
   (Absturz im Renderer 0x14034F482 / 0x14049CD56 kurz nach Levelwechsel/Teleport): verwerfen. */
static void wcache_check(void) {
    if (g_wcache_ep != (long)g_level_epoch) { g_wcache_ep = (long)g_level_epoch; g_nwcache = 0; g_nmhash = 0; }
}
static uint32_t fnv(const char* s) { uint32_t h = 2166136261u; while (*s) { h ^= (uint8_t)*s++; h *= 16777619u; } return h ? h : 1; }
static int good_str(const char* p) {
    if (!readable(p, 4)) return 0;
    int n = 0, slash = 0;
    for (; n < 200; n++) {
        if (!readable(p + n, 1)) return 0;
        char c = p[n]; if (!c) break;
        if (c < 32 || c > 126) return 0;
        if (c == '/' || c == '.') slash = 1;
    }
    return n >= 4 && n < 200 && slash;
}
static int str_score(const char* p) {   /* 3 = Modelldatei, 2 = Pfad, 1 = sonstiger Name */
    if (strstr(p, ".msh") || strstr(p, ".mdl") || strstr(p, ".obj") || strstr(p, ".kmesh")) return 3;
    if (strstr(p, ".anm")) return 1;
    if (strchr(p, '/')) return 2;
    return 1;
}
static void find_names(char* base, int depth, const char** best, int* bs) {
    if (depth > 2 || !readable(base, 0x200)) return;
    for (int off = 0; off < 0x200; off += 8) {
        char* p = *(char**)(base + off);
        if ((uintptr_t)p < 0x10000 || (uintptr_t)p > 0x7FFFFFFFFFFFull) continue;
        if (good_str(p)) { int sc = str_score(p) * 10 - depth; if (sc > *bs) { *bs = sc; *best = p; } }
        else if (depth < 2) find_names(p, depth + 1, best, bs);
    }
}
static uint32_t model_hash(void* mdl) {   /* Kennung des Modells ueber seine Groessen (Ecken/Indizes, auf beiden PCs gleich) */
    if (!mdl) return 0;
    for (int i = 0; i < g_nmhash; i++) if (g_mhash[i].mdl == mdl) return g_mhash[i].h;
    uint32_t h = 0;
    if (readable(mdl, 0x60)) {
        const uint32_t* d = (const uint32_t*)mdl;
        h = 2166136261u;
        uint32_t v[3] = { d[4], d[10], d[22] };
        for (int k = 0; k < 3; k++) { h ^= v[k]; h *= 16777619u; }
        if (!h) h = 1;
        if (g_nmhash < 64) { g_mhash[g_nmhash].mdl = mdl; g_mhash[g_nmhash].h = h; g_nmhash++; }
        logf_("Waffenmodell %p: Groessen %x/%x/%x (Kennung %08x)", mdl, v[0], v[1], v[2], h);
    }
    return h;
}
static void qrot(const float* q, const float* v, float* o) {
    float u[3] = { q[0], q[1], q[2] }, w = q[3];
    float t1[3] = { u[1]*v[2] - u[2]*v[1], u[2]*v[0] - u[0]*v[2], u[0]*v[1] - u[1]*v[0] };
    float t2[3] = { u[1]*t1[2] - u[2]*t1[1], u[2]*t1[0] - u[0]*t1[2], u[0]*t1[1] - u[1]*t1[0] };
    for (int k = 0; k < 3; k++) o[k] = v[k] + 2 * w * t1[k] + 2 * t2[k];
}
static void wcache_put(uint32_t h, char* o) {
    wcache_check();
    wcache_t* e = NULL;
    for (int i = 0; i < g_nwcache; i++) if (g_wcache[i].h == h) { e = &g_wcache[i]; break; }
    if (!e) { if (g_nwcache >= 48) return; e = &g_wcache[g_nwcache++]; e->h = h; e->relok = 0; }
    memcpy(e->snap, o, 0x300);
    if (e->relok || !g_ownpose_n || g_frame_counter - g_pready_frame > 1) return;
    /* Lage der Waffe relativ zum naechsten Knochen merken (fuer das Zeichnen ohne eigene Waffe) */
    const float* m = (const float*)(o + 0x200);
    size_t best = 0; float bd = 1e30f;
    for (size_t i = 0; i < g_ownpose_n; i++) {
        const float* q = g_ownpose + i * 16;
        float dx = q[4] - m[12], dy = q[5] - m[13], dz = q[6] - m[14], d = dx*dx + dy*dy + dz*dz;
        if (d < bd) { bd = d; best = i; }
    }
    const float* L = g_ownpose + best * 16; float qi[4] = { -L[0], -L[1], -L[2], L[3] };
    for (int r = 0; r < 4; r++) {
        float v[3] = { m[r*4], m[r*4+1], m[r*4+2] };
        if (r == 3) { v[0] -= L[4]; v[1] -= L[5]; v[2] -= L[6]; }
        qrot(qi, v, e->rel + r*4); e->rel[r*4+3] = m[r*4+3];
    }
    e->bone = (int)best; e->relok = 1;
}
/* ---- Violator: eigener Zeichenweg 0x140474470(obj, Handknochen-Matrix, Winkel, sichtbar) aus 0x14047473A / 0x1404748C6 ---- */
#define VIOL_ID(h) (0x7101A700u + (uint32_t)(h))
typedef void (*viol_t)(void* obj, float* m, float a, uint8_t vis);
static viol_t g_orig_viol;
static volatile ULONGLONG g_wviol_t[2]; static float g_viol_a[2];
static int g_viol_bone[2] = { -1, -1 }; static float g_viol_rel[2][16];
static void hook_viol(void* obj, float* m, float a, uint8_t vis) {
    g_orig_viol(obj, m, a, vis);
    if (!obj || !m) return;
    int h = *(int*)((char*)obj + 0x120) & 1;
    g_hand_obj[h] = (char*)obj; g_hand_ep[h] = (long)g_level_epoch; g_viol_a[h] = a;
    g_viol_spin[h] = *(float*)((char*)obj + 0x1C);
    g_wown_vis[h] = vis != 0; g_wown_hash[h] = VIOL_ID(h); g_wown_t[h] = g_wviol_t[h] = GetTickCount64();
    if (g_viol_bone[h] >= 0 || !g_ownpose_n || g_frame_counter - g_pready_frame > 1) return;
    size_t best = 0; float bd = 1e30f;
    for (size_t i = 0; i < g_ownpose_n; i++) {
        const float* q = g_ownpose + i * 16;
        float dx = q[4] - m[12], dy = q[5] - m[13], dz = q[6] - m[14], d = dx*dx + dy*dy + dz*dz;
        if (d < bd) { bd = d; best = i; }
    }
    const float* L = g_ownpose + best * 16; float qi[4] = { -L[0], -L[1], -L[2], L[3] };
    for (int r = 0; r < 4; r++) {
        float v[3] = { m[r*4], m[r*4+1], m[r*4+2] };
        if (r == 3) { v[0] -= L[4]; v[1] -= L[5]; v[2] -= L[6]; }
        qrot(qi, v, g_viol_rel[h] + r*4); g_viol_rel[h][r*4+3] = m[r*4+3];
    }
    g_viol_bone[h] = (int)best;
    logf_("Violator Hand %d: Knochen %d, Abstand %.1f", h, (int)best, sqrtf(bd));
}
static void viol_partner(int h) {   /* Violator des Partners an seiner Hand zeichnen */
    int b = g_viol_bone[h] >= 0 ? h : (g_viol_bone[h ^ 1] >= 0 ? h ^ 1 : -1);
    if (!g_orig_viol || b < 0 || (size_t)g_viol_bone[b] >= g_pstream_n) return;
    /* Eigene Kopie eines Handwaffen-Objekts benutzen: das echte Objekt kann beim Wegstecken verschwinden */
    static char* cp; static long cp_ep = -1;
    if (!cp) { cp = (char*)_aligned_malloc(0x1D200, 16); if (!cp) return; memset(cp, 0, 0x1D200); }
    ULONGLONG now = GetTickCount64();
    for (int k = 0; k < 2; k++) {
        int kk = k ? h ^ 1 : h;
        if (g_hand_obj[kk] && g_hand_ep[kk] == (long)g_level_epoch && g_wown_t[kk] && now - g_wown_t[kk] < 50 && readable(g_hand_obj[kk], 0x300)) {
            memcpy(cp, g_hand_obj[kk], 0x300); cp_ep = (long)g_level_epoch; break;
        }
    }
    if (cp_ep != (long)g_level_epoch) return;
    char* o = cp; *(int*)(o + 0x120) = h; o[0x124] = 0;
    const float* P = g_pstream + g_viol_bone[b] * 16; float nm[16];
    for (int r = 0; r < 4; r++) {
        qrot(P, g_viol_rel[b] + r*4, nm + r*4); nm[r*4+3] = g_viol_rel[b][r*4+3];
        if (r == 3) { nm[12] += P[4]; nm[13] += P[5]; nm[14] += P[6]; }
    }
    EnterCriticalSection(&g_pose_cs); float sp = g_remote.wspin[h]; LeaveCriticalSection(&g_pose_cs);
    if (sp == sp && sp > -1e6f && sp < 1e6f) *(float*)(o + 0x1C) = sp;   /* Klingenwinkel des Partners */
    g_orig_viol(o, nm, g_viol_a[b], 1);
}
/* ---- Enseigne-Aura: Effekt Typ 0x2C (Tabelle 0x1406B5390 + Typ*0x20: [0] Denken 0x1403CA180, [3] Start 0x1403C8F40).
   Erzeugt in 0x140474D20 ueber 0x1403E60A0. Das Original haengt die Aura an die eigene Hand (Spielermodell 0x140458680,
   Knochen 9/13, aktiv-Byte +0x1D1B8/+0x1D3F8). Fuer den Partner eine eigene Instanz, deren Denken hier nachgebildet wird. ---- */
#define AURA_TYPE 0x2C
typedef void (*fxthink_t)(char* fx);
typedef char* (*fxspawn_t)(int type, float* pos, void* r8, int r9, float a, float b, float* v, int x);
static fxthink_t g_orig_aura;
static volatile ULONGLONG g_aura_local_t; static volatile int g_aura_local_h;
static char* volatile g_paura; static long g_paura_ep; static volatile int g_paura_on; static volatile ULONGLONG g_paura_frame_t, g_paura_try_t;
static float g_paura_pos[3];
static volatile int g_paura_spawning; static volatile int g_paura_hand;
/* Modus 1 (Remaster): die sichtbare Aura ist ein globales Netz, gebaut von 0x1403C9800(fx) an der Handknochen-Matrix
   des eigenen Spielermodells (+0x428 + Knochen*0x180 + 0x10). Fuer die Partner-Aura diese Matrix kurz durch die
   Partnerhand ersetzen und das Original-Denken mit einem Ersatz-Waffenbezug laufen lassen. Nur wenn die eigene Aura aus ist. */
static void aura_mesh(char* fx) {
    if (GetTickCount64() - g_aura_local_t < 500) return;
    char* gf = ((char* (*)(void))(g_base + 0x2E98B0))();
    if (!gf || *(uint8_t*)(g_base + 0xF5F17C) != 0 || *(int*)(gf + 0x94) != 1) return;
    int h = g_paura_hand; size_t bone = h ? 13 : 9;
    char* m = ((char* (*)(void))(g_base + 0x458680))();
    if (!m || !readable(m, 0x438) || bone >= *(size_t*)(m + 0x430) || bone >= g_ownpose_n || bone >= g_pstream_n) return;
    float* E = (float*)(*(char**)(m + 0x428) + bone * 0x180 + 0x10);
    if (!readable(E, 64)) return;
    const float* L = g_ownpose + bone * 16; const float* P = g_pstream + bone * 16;
    float qi[4] = { -L[0], -L[1], -L[2], L[3] }, rel[16], nm[16], save[16];
    for (int r = 0; r < 4; r++) {
        float v[3] = { E[r*4], E[r*4+1], E[r*4+2] };
        if (r == 3) { v[0] -= L[4]; v[1] -= L[5]; v[2] -= L[6]; }
        qrot(qi, v, rel + r*4); rel[r*4+3] = E[r*4+3];
    }
    for (int r = 0; r < 4; r++) {
        qrot(P, rel + r*4, nm + r*4); nm[r*4+3] = rel[r*4+3];
        if (r == 3) { nm[12] += P[4]; nm[13] += P[5]; nm[14] += P[6]; }
    }
    static char fakeh[0x60], fakew[0x130];
    *(int*)(fakeh + 0x24) = 0; *(int*)(fakeh + 0x28) = 4; *(char**)(fakeh + 0x30) = fakew; *(int*)(fakeh + 0x48) = 1000;
    *(int*)(fakew + 0x120) = h;
    memcpy(save, E, 64); memcpy(E, nm, 64);
    *(char**)(fx + 0xB8) = fakeh;
    g_orig_aura(fx);
    *(char**)(fx + 0xB8) = NULL;
    memcpy(E, save, 64);
}
static void hook_aura_think(char* fx) {
    if (fx && !*(void**)(fx + 0xB8)) {   /* ohne Waffenbezug: nur unsere Partner-Aura (das Original stuerzt damit ab) */
        if (g_paura_spawning) { g_paura = fx; g_paura_ep = (long)g_level_epoch; }
        if (fx != g_paura) return;
    }
    if (fx && fx == g_paura) {
        if ((long)g_level_epoch != g_paura_ep || *(uintptr_t*)(fx + 0xA0) != g_base + 0x6B5390 + AURA_TYPE * 0x20) { g_paura = NULL; g_orig_aura(fx); return; }
        int on = g_paura_on && GetTickCount64() - g_paura_frame_t < 300;
        float* a = (float*)(fx + 0x8C); float* b = (float*)(fx + 0x90); float* ang = (float*)(fx + 0x94);
        if (on) {
            if (*a < 1.0f) { *a += 0.015f; if (*a > 1.0f) *a = 1.0f; } else if (*a > 1.0f) { *a -= 0.015f; if (*a < 1.0f) *a = 1.0f; }
            float k = *b * 0.05f;
            if (*b < 1.0f) { *b += k; if (*b > 1.0f) *b = 1.0f; } else if (*b > 1.0f) { *b -= k; if (*b < 1.0f) *b = 1.0f; }
            *ang += *a * 0.5f;
        } else {
            *a -= *a * 0.15f;
            float k = *b * 0.05f; if (*b > 0.0f) { *b -= k; if (*b < 0.0f) *b = 0.0f; }
        }
        memcpy(fx + 8, g_paura_pos, 12);
        if (g_ghost && readable(g_ghost, 0xE0)) *(int*)(fx + 0x64) = *(int*)(g_ghost + 0xD4);
        if (!on && *a < 0.01f) { *(uint64_t*)(fx + 0x44) = 0; g_paura = NULL; }   /* ausgeklungen: Effekt beenden */
        else { *(float*)(fx + 0x44) = 10000.0f; *(float*)(fx + 0x48) = 10000.0f; aura_mesh(fx); }
        return;
    }
    g_orig_aura(fx);
    if (!fx) return;
    char* hd = *(char**)(fx + 0xB8);
    if (!hd || !readable(hd, 0x40)) return;
    char* w = *(char**)(hd + 0x30);
    if (!w || !readable(w, 0x128)) return;
    int h = *(int*)(w + 0x120) != 0;
    char* m = ((char* (*)(void))(g_base + 0x458680))();
    if (m && readable(m + (h ? 0x1D3F8 : 0x1D1B8), 1) && *(uint8_t*)(m + (h ? 0x1D3F8 : 0x1D1B8)) == 1) { g_aura_local_h = h; g_aura_local_t = GetTickCount64(); }
}
static void aura_partner_frame(void) {   /* jedes Bild aus weapon_partner_free: Lage und Zustand der Partner-Aura */
    if (!g_orig_aura) return;
    ULONGLONG now = GetTickCount64();
    uint8_t f = g_remote.wpad[0]; int on = f & 1, h = (f >> 1) & 1;
    size_t bone = h ? 13 : 9;
    if (bone >= g_pstream_n) return;
    const float* P = g_pstream + bone * 16;
    g_paura_pos[0] = P[4]; g_paura_pos[1] = P[5]; g_paura_pos[2] = P[6];
    g_paura_on = on; g_paura_hand = h; g_paura_frame_t = now;
    if (g_paura && g_paura_ep != (long)g_level_epoch) g_paura = NULL;
    if (on && !g_paura && now - g_paura_try_t > 500) {
        g_paura_try_t = now;
        float zero[4] = {0}; int sect = g_ghost && readable(g_ghost, 0xE0) ? *(int*)(g_ghost + 0xD4) : 0;
        g_paura_spawning = 1;
        char* fx = ((fxspawn_t)(g_base + 0x3E60A0))(AURA_TYPE, g_paura_pos, (void*)(g_base + 0xF354D0), 0, 0.0f, 0.0f, zero, sect);
        g_paura_spawning = 0;
        if (fx) { g_paura_ep = (long)g_level_epoch; g_paura = fx; logf_("Partner-Aura erzeugt (Hand %d)", h); }
    }
}
/* Matrix eines Partnerknochens im Format des Spielermodells (+0x428 + Knochen*0x180 + 0x10), ueber die eigene Pose umgerechnet */
static int partner_bone_matrix(size_t bone, float* nm) {
    char* m = ((char* (*)(void))(g_base + 0x458680))();
    if (!m || !readable(m, 0x438) || bone >= *(size_t*)(m + 0x430) || bone >= g_ownpose_n || bone >= g_pstream_n) return 0;
    const float* E = (const float*)(*(char**)(m + 0x428) + bone * 0x180 + 0x10);
    if (!readable(E, 64)) return 0;
    const float* L = g_ownpose + bone * 16; const float* P = g_pstream + bone * 16;
    float qi[4] = { -L[0], -L[1], -L[2], L[3] }, rel[16];
    for (int r = 0; r < 4; r++) {
        float v[3] = { E[r*4], E[r*4+1], E[r*4+2] };
        if (r == 3) { v[0] -= L[4]; v[1] -= L[5]; v[2] -= L[6]; }
        qrot(qi, v, rel + r*4); rel[r*4+3] = E[r*4+3];
    }
    for (int r = 0; r < 4; r++) {
        qrot(P, rel + r*4, nm + r*4); nm[r*4+3] = rel[r*4+3];
        if (r == 3) { nm[12] += P[4]; nm[13] += P[5]; nm[14] += P[6]; }
    }
    return 1;
}
/* Ladeeffekt der Schattenwaffe: 0x140473A90(-, Handmatrix, Winkel, &Versatz, (int)Ladung), Ladung 0..3 bei 0x140F62EE8 + Hand*4 */
typedef void (*charge_t)(void* unused, float* m, float angle, float* off, int charge);
static void charge_partner(void) {
    for (int h = 0; h < 2; h++) {
        float c = g_remote.wcharge[h];
        if (!(c > 0.0f) || !((g_remote.wvis >> h) & 1)) continue;
        if (c > 1000.0f) c = 1000.0f;
        float nm[16];
        if (!partner_bone_matrix(h ? 13 : 9, nm)) continue;
        float off[3] = { 16.0f, 0.0f, h ? 12.0f : -9.0f };
        ((charge_t)(g_base + 0x473A90))(NULL, nm, h ? 0.0f : 3.14159265f, off, (int)c);
    }
}
/* Partnerwaffe zeichnen, wenn die eigene Hand gerade nichts zeichnet (aus partner_skin_update, jedes Bild) */
static void weapon_partner_free(void) {
    if (!g_orig_sdraw || !g_pslot || !g_pstream_n || g_ownpose_n != g_pstream_n) return;
    if (!g_have_peer || GetTickCount64() - g_remote_time > 1000) return;
    aura_partner_frame();
    charge_partner();
    ULONGLONG now = GetTickCount64();
    for (int h = 0; h < 4; h++) {
        int vis = (g_remote.wvis >> h) & 1; uint32_t want = g_remote.whash[h];
        if (vis && h < 2 && want - VIOL_ID(0) < 2u) { viol_partner(h); continue; }
        int ownviol = h < 2 && g_wviol_t[h] && now - g_wviol_t[h] < 100;
        if (!ownviol && g_wown_t[h] && now - g_wown_t[h] < 100) continue;   /* eigene Hand zeichnet: dort wird die Partnerwaffe mitgezeichnet */
        if (!vis || !want) continue;
        wcache_t* e = NULL;
        for (int i = 0; i < g_nwcache; i++) if (g_wcache[i].h == want) { e = &g_wcache[i]; break; }
        if (!e || !e->relok || (size_t)e->bone >= g_pstream_n) continue;
        static char* cp[4];
        if (!cp[h]) { cp[h] = (char*)_aligned_malloc(0x1D200, 16); if (cp[h]) memset(cp[h], 0, 0x1D200); }
        char* c = cp[h]; if (!c) continue;
        memcpy(c, e->snap, 0x300); c[0x124] = 0;
        const float* P = g_pstream + e->bone * 16; float* nm = (float*)(c + 0x200);
        const float* old = (const float*)(e->snap + 0x200);
        for (int r = 0; r < 4; r++) {
            qrot(P, e->rel + r*4, nm + r*4); nm[r*4+3] = e->rel[r*4+3];
            if (r == 3) { nm[12] += P[4]; nm[13] += P[5]; nm[14] += P[6]; }
        }
        float d[3] = { nm[12] - old[12], nm[13] - old[13], nm[14] - old[14] };
        float* bb = (float*)(c + 0xD8);   /* Huellquader mitverschieben */
        for (int k = 0; k < 3; k++) { bb[k] += d[k]; bb[3 + k] += d[k]; }
        memcpy(c + 0x130, c + 0x200, 64);
        g_orig_sdraw((void*)(g_base + 0xCD8030), c);
    }
}
static void weapon_fill(coop_packet_t* pk) {   /* Waffe gilt als gehalten, solange ihre Hand gezeichnet wird */
    static uint8_t last_vis; ULONGLONG now = GetTickCount64();
    int rendering = now - g_last_render_t < 300;
    uint8_t v = 0;
    for (int h = 0; h < 4; h++) {
        if (rendering) { if (g_wown_t[h] && now - g_wown_t[h] < 300 && g_wown_vis[h]) v |= (uint8_t)(1 << h); }
        else v |= last_vis & (1 << h);   /* Fenster ohne Fokus zeichnet nicht: letzten Stand weitergeben */
        pk->whash[h] = g_wown_hash[h];
    }
    pk->wpad[0] = (uint8_t)((now - g_aura_local_t < 300 ? 1 : 0) | (g_aura_local_h ? 2 : 0));   /* Enseigne-Aura aktiv, Hand */
    pk->wcharge[0] = *(float*)(g_base + 0xF62EE8); pk->wcharge[1] = *(float*)(g_base + 0xF62EEC);   /* Ladung der Schattenwaffe */
    last_vis = v; pk->wvis = v; pk->wspin[0] = g_viol_spin[0]; pk->wspin[1] = g_viol_spin[1];
}
static void weapon_partner_draw(void* list, char* o, int h);
static void pdraw(void* list, char* o, int slot, char* snap);
/* ---- Diagnose (Selbsttest): welche starren Modelle werden nahe beim Spieler gezeichnet? (Waffe suchen) ---- */
static void hook_static_draw(void* list, void* obj) {
    if (g_dlog) {   /* DIAG: welche Aufrufstellen zeichnen starre Modelle direkt am Spieler? */
        static uintptr_t seenra[24]; static int nra;
        char* player = *(char* volatile*)(g_base + RVA_PLAYER_GLOBAL);
        uintptr_t r = (uintptr_t)__builtin_return_address(0) - g_base;
        if (nra < 24 && obj && player && readable(obj, 0x300) && readable(player, 0x30)) {
            char* o = (char*)obj;
            float ex = *(float*)(o + 0x230) - *(float*)(player + 0x20), ey = *(float*)(o + 0x234) - *(float*)(player + 0x24), ez = *(float*)(o + 0x238) - *(float*)(player + 0x28);
            if (ex*ex + ey*ey + ez*ez < 250.0f*250.0f) {
                int k = 0; for (int i = 0; i < nra; i++) if (seenra[i] == r) k = 1;
                if (!k) {
                    seenra[nra++] = r;
                    uint32_t* m = *(uint32_t**)(o + 0x108);
                    logf_("DIAG Modell am Spieler aus %llx: vt %llx, +120=%d +124=%d, Groessen %x/%x/%x", (unsigned long long)(r + 0x140000000ull),
                          (unsigned long long)(*(uintptr_t*)o - g_base + 0x140000000ull), *(int*)(o + 0x120), *(uint8_t*)(o + 0x124),
                          m && readable(m, 0x60) ? m[4] : 0, m && readable(m, 0x60) ? m[10] : 0, m && readable(m, 0x60) ? m[22] : 0);
                }
            }
        }
    }
    if (g_anim_mode == 3 && obj) {
        static ULONGLONG t0; static void* seen[40]; static int nseen;
        char* player = *(char* volatile*)(g_base + RVA_PLAYER_GLOBAL);
        ULONGLONG now = GetTickCount64();
        if (player && !in_main_menu(player) && now - g_player_since_g > 3000) {
            if (!t0) t0 = now;
            if (now - t0 < 30000 && nseen < 40 && readable(obj, 0x640)) {
                char* o = (char*)obj;
                float dx = *(float*)(o + 0x20) - *(float*)(player + 0x20), dy = *(float*)(o + 0x24) - *(float*)(player + 0x24), dz = *(float*)(o + 0x28) - *(float*)(player + 0x28);
                float ex = *(float*)(o + 0x230) - *(float*)(player + 0x20), ey = *(float*)(o + 0x234) - *(float*)(player + 0x24), ez = *(float*)(o + 0x238) - *(float*)(player + 0x28);
                if (dx*dx + dy*dy + dz*dz < 300.0f*300.0f || ex*ex + ey*ey + ez*ez < 300.0f*300.0f) {
                    int known = 0; for (int i = 0; i < nseen; i++) if (seen[i] == obj) known = 1;
                    if (!known) {
                        seen[nseen++] = obj;
                        uintptr_t vt = *(uintptr_t*)o;
                        logf_("Nahes Modell %p vt=%llx aus %llx: pos(+20)=(%.0f %.0f %.0f) pos(+230)=(%.0f %.0f %.0f) +108=%p +110=%p +118=%p",
                              obj, (unsigned long long)(vt - g_base + 0x140000000ull),
                              (unsigned long long)((uintptr_t)__builtin_return_address(0) - g_base + 0x140000000ull),
                              dx, dy, dz, ex, ey, ez, *(void**)(o + 0x108), *(void**)(o + 0x110), *(void**)(o + 0x118));
                    }
                }
            }
        }
    }
    uintptr_t ra0 = (uintptr_t)__builtin_return_address(0) - g_base;
    if ((ra0 == 0x474A18 || ra0 == 0x47C8BE || ra0 == 0x47CA53) && obj && readable(obj, 0x300)) {   /* Handwaffen (Sprung bei 0x474A07 entfernt) und die zwei Sonderwaffen */
        char* o = (char*)obj; int h = ra0 == 0x47C8BE ? 2 : ra0 == 0x47CA53 ? 3 : (*(int*)(o + 0x120) & 1);
        int vis = *(uint8_t*)(o + 0x124) == 0;
        void* mdl = *(void**)(o + 0x108);
        uint32_t hs = model_hash(mdl);
        if (!hs && h >= 2) hs = 0x5EC0000u + h;   /* Sonderwaffe ohne Modellzeiger: feste Kennung */
        g_wown_vis[h] = vis; g_wown_hash[h] = hs; g_wown_t[h] = GetTickCount64();
        if (h < 2) { g_hand_obj[h] = o; g_hand_ep[h] = (long)g_level_epoch; }
        if (vis && hs) wcache_put(hs, o);
        if (vis) g_orig_sdraw(list, obj);
        weapon_partner_draw(list, o, h);
        return;
    }
    g_orig_sdraw(list, obj);
    /* Waffen/Handmodelle des Spielers (Aufrufe aus 0x14047C8B9, 0x14047CA4E, 0x140474A13) auch beim Partner zeichnen */
    uintptr_t ra = (uintptr_t)__builtin_return_address(0) - g_base;
    int slot = ra == 0x47C8BE ? 0 : ra == 0x47CA53 ? 1 : -1;
    if (slot >= 0 && obj) pdraw(list, (char*)obj, slot, NULL);
}

static volatile LONG g_wd_calls, g_wd_nopeer, g_wd_novis, g_wd_drawn, g_wd_gate;
static void weapon_diag(void) {
    if (!g_dlog) return;
    static ULONGLONG nx; static int cnt; ULONGLONG now = GetTickCount64();
    if (now < nx || cnt >= 40) return; nx = now + 2000; cnt++;
    logf_("WDIAG eigene Hand0 vis %d %08x, Hand1 vis %d %08x | Partner vis %d %08x %08x | Aufrufe %ld ohnePeer %ld unsichtbar %ld Sperre %ld gezeichnet %ld | pslot %u frame %ld pready %ld own %d strm %d",
          g_wown_vis[0], g_wown_hash[0], g_wown_vis[1], g_wown_hash[1], g_remote.wvis, g_remote.whash[0], g_remote.whash[1],
          g_wd_calls, g_wd_nopeer, g_wd_novis, g_wd_gate, g_wd_drawn, (unsigned)g_pslot, (long)g_frame_counter, (long)g_pready_frame, (int)g_ownpose_n, (int)g_pstream_n);
}
static void weapon_partner_draw(void* list, char* o, int h) {
    uint32_t want = 0; int vis = 0;
    InterlockedIncrement(&g_wd_calls); weapon_diag();
    if (!g_have_peer || GetTickCount64() - g_remote_time > 1000) { InterlockedIncrement(&g_wd_nopeer); return; }
    EnterCriticalSection(&g_pose_cs); vis = (g_remote.wvis >> h) & 1; want = g_remote.whash[h]; LeaveCriticalSection(&g_pose_cs);
    if (!vis) { InterlockedIncrement(&g_wd_novis); return; }
    if (want - VIOL_ID(0) < 2u) return;   /* Violator des Partners: eigener Weg (viol_partner) */
    wcache_check();
    char* m = NULL;
    for (int i = 0; i < g_nwcache; i++) if (g_wcache[i].h == want) { m = g_wcache[i].snap; break; }
    if (!m && want != g_wown_hash[h]) {   /* Modell hier noch nie gesehen: einmal melden, eigenes Modell zeigen */
        static uint32_t told[16]; static int nt; int k = 0;
        for (int i = 0; i < nt; i++) if (told[i] == want) k = 1;
        if (!k && nt < 16) { told[nt++] = want; logf_("Partnerwaffe %08x (Hand %d) hier noch unbekannt: zeige eigenes Modell", want, h); }
    }
    pdraw(list, o, 2 + h, m);
}

static void pdraw(void* list, char* o, int slot, char* snap) {   /* Kopie eines starren Modells an die Partnerhand setzen und zeichnen */
    if (GetTickCount64() - g_player_since_g < 3000) return;   /* nicht direkt nach dem Laden eines Levels */
    if (!g_pslot || g_frame_counter - g_pready_frame > 1 || g_ownpose_n != g_pstream_n || !g_pstream_n) { if (slot >= 2) InterlockedIncrement(&g_wd_gate); return; }
    if (slot >= 2) InterlockedIncrement(&g_wd_drawn);
    {
        static char* cp[6];
        if (!cp[slot]) { cp[slot] = (char*)_aligned_malloc(0x1D200, 16); if (cp[slot]) memset(cp[slot], 0, 0x1D200); }
        char* c = cp[slot];
        if (!c || !readable(o, 0x300)) return;
        if (snap && snap != o) {   /* Modell-Teil aus dem gemerkten Abbild der Partnerwaffe, Lage aus der eigenen Hand */
            memcpy(c, snap, 0x300);
            memcpy(c + 0x10, o + 0x10, 0xF0); memcpy(c + 0x130, o + 0x130, 0x40); memcpy(c + 0x200, o + 0x200, 0x40);
        } else memcpy(c, o, 0x300);
        c[0x124] = 0;
        const float* m = (const float*)(o + 0x200);
        /* naechsten Knochen der eigenen Haltung zur Waffenposition suchen */
        size_t best = 0; float bd = 1e30f;
        for (size_t i = 0; i < g_ownpose_n; i++) {
            const float* e = g_ownpose + i * 16;
            float dx = e[4] - m[12], dy = e[5] - m[13], dz = e[6] - m[14], d = dx*dx + dy*dy + dz*dz;
            if (d < bd) { bd = d; best = i; }
        }
        const float* L = g_ownpose + best * 16; const float* P = g_pstream + best * 16;
        float qL[4] = { -L[0], -L[1], -L[2], L[3] }, qPp[4] = { P[0], P[1], P[2], P[3] }, R[4];
        if (g_variant & 1) { qPp[0] = -P[0]; qPp[1] = -P[1]; qPp[2] = -P[2]; qL[0] = L[0]; qL[1] = L[1]; qL[2] = L[2]; }
        qmul(qPp, qL, R);
        float* nm = (float*)(c + 0x200);
        for (int r = 0; r < 4; r++) {
            float v[3] = { m[r*4], m[r*4+1], m[r*4+2] };
            if (r == 3) { v[0] -= L[4]; v[1] -= L[5]; v[2] -= L[6]; }
            float u[3] = { R[0], R[1], R[2] }, w = R[3];
            float t1[3] = { u[1]*v[2] - u[2]*v[1], u[2]*v[0] - u[0]*v[2], u[0]*v[1] - u[1]*v[0] };
            float t2[3] = { u[1]*t1[2] - u[2]*t1[1], u[2]*t1[0] - u[0]*t1[2], u[0]*t1[1] - u[1]*t1[0] };
            for (int k = 0; k < 3; k++) nm[r*4+k] = v[k] + 2 * w * t1[k] + 2 * t2[k] + (r == 3 ? P[4 + k] : 0);
            nm[r*4+3] = m[r*4+3];
        }
        memcpy(c + 0x130, c + 0x200, 64);   /* kein Bewegungsunschaerfe-Sprung */
        g_orig_sdraw(list, c);
    }
}

/* ---------------- Gegner (KI-Figuren) ---------------- */
typedef void (*aitick_t)(void*);
static aitick_t g_orig_aitick;
#define MAX_ACTORS 512
typedef struct { char* obj; uintptr_t vt; float sx, sy, sz; ULONGLONG last_seen; float lasthp; int laststate; int own; int anim, aloop, aforce; float ablend; uint16_t aseq; int applied_aseq; float last_set_yaw; int frozen; int must_die; int hp_pct; } actor_t;
static actor_t g_actors[MAX_ACTORS]; static int g_nactors; static LONG g_actor_epoch = -1;
/* Kill-Liste: beim Partner gestorbene Gegner dieses Levels. Wird hier ein passender Gegner (Klasse + Startposition) lebend aktiv, stirbt er sofort. */
typedef struct { uint32_t vt, lvl; float sx, sy, sz; } kill_t;
#define KILL_MAX 256
static kill_t g_kill[KILL_MAX]; static volatile int g_kill_n; static LONG g_kill_epoch = -1;

static const char* class_name(uintptr_t vt) {   /* MSVC-RTTI: vtable[-1] -> COL -> TypeDescriptor-Name ".?AV...@@" */
    if (vt - g_base > 0x1100000) return "?";
    uintptr_t col = *(uintptr_t*)(vt - 8);
    if (col - g_base > 0x1100000) return "?";
    uint32_t td = *(uint32_t*)(col + 0xC);
    const char* n = (const char*)(g_base + td + 0x10);
    return n[0] == '.' ? n + 4 : n;
}

static FILE* g_adump; static char* g_adump_obj; static ULONGLONG g_adump_next, g_adump_start;
/* Zeiger -> Index, ohne Sperre lesbar (fuer den Animations-Hook) */
#define AHASH 2048
static char* volatile g_ahash_obj[AHASH]; static volatile int g_ahash_idx[AHASH];
static void ahash_put(char* a, int idx) {
    unsigned h = (unsigned)((uintptr_t)a >> 4) & (AHASH - 1);
    for (int k = 0; k < AHASH; k++, h = (h + 1) & (AHASH - 1))
        if (!g_ahash_obj[h] || g_ahash_obj[h] == a) { g_ahash_idx[h] = idx; g_ahash_obj[h] = a; return; }
}
static int ahash_get(char* a) {
    unsigned h = (unsigned)((uintptr_t)a >> 4) & (AHASH - 1);
    for (int k = 0; k < 64; k++, h = (h + 1) & (AHASH - 1)) {
        char* o = g_ahash_obj[h];
        if (!o) return -1;
        if (o == a) return g_ahash_idx[h];
    }
    return -1;
}
static void actor_seen(char* a) {
    ULONGLONG now = GetTickCount64();
    if (g_actor_epoch != g_level_epoch) { g_nactors = 0; g_actor_epoch = g_level_epoch; memset((void*)g_ahash_obj, 0, sizeof g_ahash_obj); }
    int i;
    for (i = 0; i < g_nactors; i++) if (g_actors[i].obj == a) break;
    if (i == g_nactors) {
        if (g_nactors >= MAX_ACTORS) return;
        actor_t* t = &g_actors[g_nactors++];
        t->obj = a; t->vt = *(uintptr_t*)a; t->sx = *(float*)(a + 0x20); t->sy = *(float*)(a + 0x24); t->sz = *(float*)(a + 0x28);
        t->lasthp = *(float*)(a + 0x2D8); t->laststate = *(int*)(a + 0x300); t->own = 1; t->anim = -1; t->aseq = 0; t->applied_aseq = -1;
        t->hp_pct = 100;
        ahash_put(a, g_nactors - 1);
        if (g_diag_actors) logf_("Figur #%d %p %s bei (%.0f %.0f %.0f) Zustand %d Leben %.0f Winkel %.2f/%.2f", i, a, class_name(t->vt), t->sx, t->sy, t->sz, *(int*)(a + 0x300), t->lasthp, *(float*)(a + 0x18), *(float*)(a + 0x1C));
    }
    g_actors[i].last_seen = now;
    if (g_actors[i].hp_pct != g_hp_pct) {   /* Gegner-Leben skalieren (nicht Govis); bei Aenderung der Einstellung lebende Gegner nachskalieren */
        float hp = *(float*)(a + 0x2D8); const char* cn = class_name(g_actors[i].vt);
        if (hp > 0.0f && *(int*)(a + 0x300) != 0 && !(cn && strstr(cn, "Govi")))
            *(float*)(a + 0x2D8) = hp * (float)g_hp_pct / (float)g_actors[i].hp_pct;
        g_actors[i].hp_pct = g_hp_pct;
    }
    if (g_diag_actors) {
        float hp = *(float*)(a + 0x2D8); int st = *(int*)(a + 0x300);
        if (hp != g_actors[i].lasthp || (st != g_actors[i].laststate && hp <= 0))
            logf_("Figur #%d %s Leben %.1f -> %.1f, Zustand %d -> %d", i, class_name(g_actors[i].vt), g_actors[i].lasthp, hp, g_actors[i].laststate, st);
        g_actors[i].lasthp = hp; g_actors[i].laststate = st;
    }
    /* Diagnose: alle Figuren naeher als 2000 Einheiten 60 s lang 5x/s speichern, um Lebenspunkte zu finden */
    if (g_diag_actors == 1) {
        char* me = *(char* volatile*)(g_base + RVA_PLAYER_GLOBAL);
        if (!me || in_main_menu(me) || now - g_player_since_g < 3000) return;
        float dx = *(float*)(a + 0x20) - *(float*)(me + 0x20), dy = *(float*)(a + 0x24) - *(float*)(me + 0x24), dz = *(float*)(a + 0x28) - *(float*)(me + 0x28);
        if (!g_adump) {
            char fn[MAX_PATH]; snprintf(fn, sizeof fn, "%scoopmod_actor.bin", g_dir);
            g_adump = fopen(fn, "wb"); g_adump_start = now;
            logf_("Figuren-Aufzeichnung startet (60 s). Bitte Gegner angreifen und toeten.");
        }
        if (now - g_adump_start > 60000) { fclose(g_adump); g_adump = NULL; g_diag_actors = 2; logf_("Figuren-Aufzeichnung beendet."); return; }
        static ULONGLONG nextrec[MAX_ACTORS];
        if (dx*dx + dy*dy + dz*dz < 2000.0f * 2000.0f && now >= nextrec[i] && readable(a, 0x1000)) {
            nextrec[i] = now + 200;
            uint32_t hdr[2] = { (uint32_t)(now - g_adump_start), (uint32_t)i };
            fwrite(hdr, 4, 2, g_adump); fwrite(a, 1, 0x1000, g_adump);
        }
    }
}
static SRWLOCK g_act_lock = SRWLOCK_INIT;
static int g_dmg_hooks;
/* ---- Gegnerpositionen ----
   Besitzer eines Gegners ist der Spieler, der naeher steht (mit Hysterese). Der Besitzer sendet Position und
   Blickrichtung; beim anderen laeuft die KI weiter (Animation, Schaden), wird aber nach jedem Tick auf die
   Position des Besitzers gezogen. */
typedef struct { uint32_t vt; float sx, sy, sz, x, y, z, yaw; ULONGLONG t; int anim, aloop, aforce; float ablend; int aseq; } rstate_t;
#define RSTATE_MAX 64
static rstate_t g_rstate[RSTATE_MAX]; static int g_rstate_n;
static LONG g_act_applied;
static int partner_pos(float* x, float* y, float* z) {
    if (!g_remote.has_player || !g_remote_time || GetTickCount64() - g_remote_time > 2000 || g_remote.level_id != g_local_level) return 0;
    *x = g_remote.x; *y = g_remote.y; *z = g_remote.z; return 1;
}
static void act_recv(const coop_act_t* in, int n) {   /* Netz-Thread */
    AcquireSRWLockExclusive(&g_act_lock);
    ULONGLONG now = GetTickCount64();
    for (int k = 0; k < n; k++) {
        const coop_act_t* a = &in[k]; int i;
        for (i = 0; i < g_rstate_n; i++)
            if (g_rstate[i].vt == a->vt && g_rstate[i].sx == a->sx && g_rstate[i].sy == a->sy && g_rstate[i].sz == a->sz) break;
        if (i == g_rstate_n) {
            if (g_rstate_n < RSTATE_MAX) g_rstate_n++;
            else { int o = 0; for (int j = 1; j < RSTATE_MAX; j++) if (g_rstate[j].t < g_rstate[o].t) o = j; i = o; }
        }
        rstate_t* r = &g_rstate[i];
        r->vt = a->vt; r->sx = a->sx; r->sy = a->sy; r->sz = a->sz; r->x = a->x; r->y = a->y; r->z = a->z; r->yaw = a->yaw; r->t = now; r->anim = a->anim; r->aloop = a->aloop; r->aforce = a->aforce; r->ablend = a->ablend; r->aseq = a->aseq;
    }
    ReleaseSRWLockExclusive(&g_act_lock);
}
static int act_collect(coop_act_t* out, int max) {   /* Netz-Thread: eigene Gegner einsammeln */
    char* p = *(char* volatile*)(g_base + RVA_PLAYER_GLOBAL);
    if (!p || !readable(p, 0x30) || in_main_menu(p)) return 0;
    float px = *(float*)(p + 0x20), py = *(float*)(p + 0x24), pz = *(float*)(p + 0x28), rx, ry, rz;
    if (!partner_pos(&rx, &ry, &rz)) return 0;
    int n = 0; ULONGLONG now = GetTickCount64();
    AcquireSRWLockShared(&g_act_lock);
    /* die (bis zu max) dem Partner naechsten eigenen Gegner auswaehlen */
    int sel[ACT_PER_PK]; float sd[ACT_PER_PK]; int ns = 0;
    for (int i = 0; i < g_nactors; i++) {
        actor_t* t = &g_actors[i]; char* a = t->obj;
        if (!t->own || now - t->last_seen > 500 || !readable(a, 0x400) || *(float*)(a + 0x2D8) <= 0) continue;
        float dx = *(float*)(a + 0x20) - rx, dy = *(float*)(a + 0x24) - ry, dz = *(float*)(a + 0x28) - rz;
        float d = dx*dx + dy*dy + dz*dz;
        if (d > 5000.0f * 5000.0f) continue;
        int k = ns < max ? ns++ : max;
        if (k == max) { if (d >= sd[max - 1]) continue; k = max - 1; }
        while (k > 0 && sd[k - 1] > d) { sd[k] = sd[k - 1]; sel[k] = sel[k - 1]; k--; }
        sd[k] = d; sel[k] = i;
    }
    for (int j = 0; j < ns; j++) {
        actor_t* t = &g_actors[sel[j]]; char* a = t->obj;
        coop_act_t* o = &out[n++];
        o->vt = (uint32_t)(t->vt - g_base + 0x140000000ull);
        o->sx = (int16_t)lrintf(t->sx); o->sy = (int16_t)lrintf(t->sy); o->sz = (int16_t)lrintf(t->sz);
        o->aseq = t->aseq; o->anim = (int16_t)t->anim; o->aloop = (uint8_t)t->aloop; o->aforce = (uint8_t)t->aforce; o->ablend = t->ablend;
        o->x = *(float*)(a + 0x20); o->y = *(float*)(a + 0x24); o->z = *(float*)(a + 0x28);
        { float* m = (float*)(a + 0x200); o->yaw = atan2f(m[2], m[0]); }   /* sichtbare Drehung (Matrix-Zeile 0 = cos, 0, sin) */
    }
    ReleaseSRWLockShared(&g_act_lock);
    return n;
}
/* ---- Gegneranimationen ----
   0x1402C5E20 SetAnim(comp, anim, blend, loop, force). Komponente des Gegners = Gegner + 0x438.
   Eigene Gegner: Aufruf merken und mitsenden. Fremde (lebende) Gegner: lokale KI darf keine Animation
   setzen; stattdessen wird die Animation des Besitzers abgespielt. */
#define RVA_SETANIM 0x2C5E20
typedef void (*setanim_t)(void*, int, float, int, uint8_t);
static setanim_t g_setanim_tramp;
static __thread int t_applying;
static volatile int g_puppets_on;
static LONG g_anim_blocked, g_anim_applied;
static void hook_setanim(char* comp, int anim, float blend, int loop, uint8_t force) {
    if (g_puppets_on || g_have_peer) {
        int idx = ahash_get(comp - 0x438);
        if (idx >= 0 && idx < g_nactors && g_actors[idx].obj == comp - 0x438) {
            actor_t* t = &g_actors[idx];
            if (t->own || !g_puppets_on) { t->anim = anim; t->ablend = blend; t->aloop = loop; t->aforce = force; t->aseq++; }
            else if (!t_applying && *(float*)(comp - 0x438 + 0x2D8) > 0) { InterlockedIncrement(&g_anim_blocked); return; }
        }
    }
    g_setanim_tramp(comp, anim, blend, loop, force);
}
/* Animationsnummer gegen die Animationsliste der Komponente pruefen (comp+0x80 -> {+8 Daten, +0x10 Anzahl}).
   Eine fremde Nummer ausserhalb der Liste lief in 0x1402C61C0 in einen Absturz (z. B. Marrow Gates bei unterschiedlichem Stand). */
static int anim_valid(char* comp, int anim) {
    if (anim < 0 || !readable(comp + 0x80, 0x20)) return 0;
    char* lst = *(char**)(comp + 0x80);
    if (!lst || !*(char**)(comp + 0x88) || !*(char**)(comp + 0x98) || !readable(lst, 0x18)) return 0;
    uint64_t n = *(uint64_t*)(lst + 0x10);
    return (uint64_t)anim < n && n < 100000;
}
static int install_setanim_hook(void) {
    unsigned char* f = (unsigned char*)(g_base + RVA_SETANIM);
    static const unsigned char pro[15] = { 0x48,0x8B,0xC4, 0x44,0x89,0x48,0x20, 0x89,0x50,0x10, 0x55, 0x56, 0x57, 0x41,0x54 };
    if (memcmp(f, pro, 15)) return 0;
    unsigned char* tr = VirtualAlloc(NULL, 64, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    if (!tr) return 0;
    memcpy(tr, pro, 15);
    tr[15] = 0xFF; tr[16] = 0x25; *(uint32_t*)(tr + 17) = 0; *(uintptr_t*)(tr + 21) = (uintptr_t)(f + 15);
    g_setanim_tramp = (setanim_t)tr;
    DWORD old; VirtualProtect(f, 15, PAGE_EXECUTE_READWRITE, &old);
    unsigned char j[15]; j[0] = 0xFF; j[1] = 0x25; *(uint32_t*)(j + 2) = 0; *(uintptr_t*)(j + 6) = (uintptr_t)hook_setanim; j[14] = 0x90;
    memcpy(f, j, 15);
    VirtualProtect(f, 15, old, &old);
    FlushInstructionCache(GetCurrentProcess(), f, 15);
    return 1;
}
static int g_setanim_ok;
static volatile int g_rot_sign; static LONG g_rot_dbg;
static void hook_dmg(char* a);
typedef void (*dmg_t)(void*);
static dmg_t g_orig_dmg;
/* ---- Geschosse ----
   0x14025EF10 FireWeapon(quelle = [Figur+0x1A8], ziel, waffe, pos, ...) liefert das Geschoss.
   Fremde (eingefrorene) Gegner duerfen lokal nicht feuern: das Geschoss des Besitzers trifft nur dessen Spieler. */
#define RVA_FIRE 0x25EF10
#define FIRE_SITES 0x267ACE, 0x267B9E, 0x267FD9, 0x269321, 0x26DD70, 0x273064, 0x27486D, 0x27627D, 0x2A0530, 0x35A878, 0x36FA97, 0x371252, 0x371831, 0x376EA8, 0x377514, 0x37D0C6, 0x3800E3, 0x380453, 0x3807E1, 0x385ED5, 0x38C094, 0x395E29, 0x39CFDC, 0x3A0425, 0x3A219D, 0x3AA538, 0x3AA804, 0x3AC13F, 0x3AC4DE, 0x3AC784, 0x3AFF4E, 0x3B01CE, 0x3B04B3, 0x3B26E2, 0x3B4D93, 0x3B57BE, 0x3B6BA5, 0x3B6CD7, 0x3B6E1E, 0x3BB1CA, 0x3BC264, 0x3C317A, 0x3C383C, 0x3C8D66, 0x3FA00F, 0x3FA27F, 0x449565, 0x449742, 0x449825, 0x449B1E, 0x449EE0, 0x449FB5, 0x467C31, 0x467D21, 0x478708, 0x47893A, 0x478B5D, 0x478E76, 0x478FA2, 0x47948C
typedef void* (*fire_t)(void*, void*, void*, void*, void*, void*, void*, void*);
static fire_t g_orig_fire; static int g_fire_hooks; static LONG g_fire_blocked;
static void* hook_fire(void* src, void* b, void* c, void* d, void* e, void* f, void* g, void* h);
static __thread int t_ghost_fire;
static int ghost_has(char* p);
static void ghost_fire_sent(void* src, int weapon, const float* pos, const float* dir, int a6);
static char* volatile g_gproj[64]; static volatile int g_ghost_w;
static void hook_aitick(void* a) {
    int idx = -1;
    if (a && readable(a, 0x400)) {
        AcquireSRWLockExclusive(&g_act_lock); actor_seen((char*)a);
        for (int i = 0; i < g_nactors; i++) if (g_actors[i].obj == (char*)a) { idx = i; break; }
        ReleaseSRWLockExclusive(&g_act_lock);
    }
    /* Fremde, lebende Gegner: eigene KI-Entscheidungen (Angriffe, Geschosse) abschalten.
       Bit 26 in +0x290 laesst den Tick den Denk-Aufruf (vtable+0x38) ueberspringen; Schaden wird dann hier verarbeitet. */
    /* Govis sind feste Objekte (kein Angriff, keine Bewegung): nie als Marionette fuehren, jeder Spieler steuert seine selbst;
       Schaden/Tod laufen weiter ueber den Schadensabgleich. Als Marionette blinkten sie beim Gast. */
    int is_static = 0;
    if (idx >= 0) { const char* cn = class_name(g_actors[idx].vt); is_static = cn && strstr(cn, "Govi"); if (is_static) g_actors[idx].own = 1; }
    int freeze = idx >= 0 && !is_static && g_anim_mode == 2 && g_puppets_on && !g_actors[idx].own && *(float*)((char*)a + 0x2D8) > 0;
    uint32_t fl_old = 0;
    if (idx >= 0 && !g_actors[idx].must_die && g_kill_n) {
        char* c = (char*)a; float hp = *(float*)(c + 0x2D8); int st = *(int*)(c + 0x300);
        AcquireSRWLockExclusive(&g_act_lock);
        actor_t* t = &g_actors[idx]; uint32_t vt = (uint32_t)(t->vt - g_base + 0x140000000ull);
        for (int i = 0; i < g_kill_n; i++) {
            kill_t* k = &g_kill[i]; float dx = k->sx - t->sx, dy = k->sy - t->sy, dz = k->sz - t->sz;
            if (k->vt != vt || k->lvl != g_local_level || dx*dx + dy*dy + dz*dz >= 32.0f * 32.0f) continue;
            g_kill[i] = g_kill[--g_kill_n];
            if (hp > 0.0f && st != 0) { t->must_die = 1; logf_("Kill-Liste: %s beim Partner schon tot, stirbt hier", class_name(t->vt)); }
            break;
        }
        ReleaseSRWLockExclusive(&g_act_lock);
    }
    if (idx >= 0 && g_actors[idx].must_die) {   /* beim Partner tot: sobald hier wieder Leben > 0 (Betaeubung), toedlichen Treffer einspeisen */
        char* c = (char*)a; float hp = *(float*)(c + 0x2D8); int st = *(int*)(c + 0x300);
        if (st == 0) g_actors[idx].must_die = 0;
        else if (hp > 0.0f) {
            *(float*)(c + 0x2D4) = hp + 1000.0f;
            int32_t ht[3] = { 1, 1, 0 }; memcpy(c + 0x364, ht, 12);
            g_orig_dmg(c);
            *(float*)(c + 0x2D4) = 0.0f;
            logf_("Gegner nachgetoetet: %s Leben %.1f, Zustand %d", class_name(g_actors[idx].vt), *(float*)(c + 0x2D8), *(int*)(c + 0x300));
            if (*(int*)(c + 0x300) == 0) g_actors[idx].must_die = 0;
        }
    }
    if (freeze) {
        hook_dmg((char*)a);
        *(float*)((char*)a + 0x2D4) = 0.0f;
        if (*(float*)((char*)a + 0x2D8) <= 0) freeze = 0;
    }
    if (freeze) { fl_old = *(uint32_t*)((char*)a + 0x290); *(uint32_t*)((char*)a + 0x290) = fl_old | 0x04000000u; }
    g_orig_aitick(a);
    if (freeze) *(uint32_t*)((char*)a + 0x290) = (*(uint32_t*)((char*)a + 0x290) & ~0x04000000u) | (fl_old & 0x04000000u);
    if (idx >= 0) g_actors[idx].frozen = freeze;
    if (idx >= 0 && g_dlog) {   /* Diagnose Govi-Blinken: Aenderungen von Besitz/Zustand/Flags/Anim protokollieren */
        static struct { int own, st, anim, frz; uint32_t fl; } pv[MAX_ACTORS]; static LONG lines;
        actor_t* t = &g_actors[idx]; char* c = (char*)a;
        const char* cn = class_name(t->vt);
        if (cn && strstr(cn, "Govi") && lines < 3000) {
            int st = *(int*)(c + 0x300), an = *(int*)(c + 0x438 + 0x50); uint32_t fl = *(uint32_t*)(c + 0x290);
            if (pv[idx].own != t->own || pv[idx].st != st || pv[idx].anim != an || pv[idx].fl != fl || pv[idx].frz != freeze) {
                lines++;
                logf_("GOVI #%d eigen %d->%d frz %d->%d Zust %d->%d Anim %d->%d Flags %08x->%08x pos=(%.0f %.0f %.0f) Leben %.0f",
                      idx, pv[idx].own, t->own, pv[idx].frz, freeze, pv[idx].st, st, pv[idx].anim, an, pv[idx].fl, fl,
                      *(float*)(c + 0x20), *(float*)(c + 0x24), *(float*)(c + 0x28), *(float*)(c + 0x2D8));
                pv[idx].own = t->own; pv[idx].st = st; pv[idx].anim = an; pv[idx].fl = fl; pv[idx].frz = freeze;
            }
        }
    }
    if (idx < 0 || g_anim_mode != 2 || is_static) return;
    char* c = (char*)a; float rx, ry, rz;
    if (!partner_pos(&rx, &ry, &rz)) { g_actors[idx].own = 1; g_puppets_on = 0; return; }
    g_puppets_on = g_setanim_ok;
    char* p = *(char* volatile*)(g_base + RVA_PLAYER_GLOBAL);
    if (!p || !readable(p, 0x30)) return;
    float ax = *(float*)(c + 0x20), ay = *(float*)(c + 0x24), az = *(float*)(c + 0x28);
    float dl = sqrtf((ax - *(float*)(p + 0x20)) * (ax - *(float*)(p + 0x20)) + (ay - *(float*)(p + 0x24)) * (ay - *(float*)(p + 0x24)) + (az - *(float*)(p + 0x28)) * (az - *(float*)(p + 0x28)));
    float dr = sqrtf((ax - rx) * (ax - rx) + (ay - ry) * (ay - ry) + (az - rz) * (az - rz));
    actor_t* t = &g_actors[idx];
    if (dl < dr - 150.0f) t->own = 1;
    else if (dr < dl - 150.0f) t->own = 0;
    else if (dl == dr) t->own = g_is_host;
    if (t->own || *(float*)(c + 0x2D8) <= 0) return;
    /* fremder Gegner: auf die Position des Besitzers ziehen */
    AcquireSRWLockShared(&g_act_lock);
    int16_t sx = (int16_t)lrintf(t->sx), sy = (int16_t)lrintf(t->sy), sz = (int16_t)lrintf(t->sz);
    uint32_t vt = (uint32_t)(t->vt - g_base + 0x140000000ull);
    ULONGLONG now = GetTickCount64();
    for (int i = 0; i < g_rstate_n; i++) {
        rstate_t* r = &g_rstate[i];
        if (r->vt != vt || r->sx != sx || r->sy != sy || r->sz != sz || now - r->t > 500) continue;
        float ddx = r->x - ax, ddy = r->y - ay, ddz = r->z - az;
        float k = (ddx*ddx + ddy*ddy + ddz*ddz > 400.0f * 400.0f) ? 1.0f : 0.35f;   /* weit weg: springen, sonst gleiten */
        *(float*)(c + 0x20) = ax + ddx * k; *(float*)(c + 0x24) = ay + ddy * k; *(float*)(c + 0x28) = az + ddz * k;
        float yold = *(float*)(c + 0x18);
        *(float*)(c + 0x18) = r->yaw;   /* voll uebernehmen, sonst dreht die lokale KI ihn schraeg */
        /* Die Darstellung nutzt die Weltmatrix +0x200 (Zeilen, Translation +0x230), die im Tick schon aus der
           alten Blickrichtung gebaut wurde: um die Differenz um die Hochachse drehen und Position setzen. */
        {
            float* m = (float*)(c + 0x200);
            float myaw = atan2f(m[2], m[0]);
            float d = r->yaw - myaw;
            if (InterlockedIncrement(&g_rot_dbg) % 300 == 1)
                logf_("Drehung: Ziel %.2f, Matrix vorher %.2f, Winkel lokal %.2f, Matrix seit letztem Setzen veraendert um %.2f", r->yaw, myaw, yold, myaw - t->last_set_yaw);
            t->last_set_yaw = r->yaw;
            /* Drehsinn einmalig bestimmen: Matrix um -yold zurueckdrehen muss Zeile 0 auf +x legen */
            if (!g_rot_sign && fabsf(sinf(yold)) > 0.5f) {
                float cs = cosf(-yold), sn = sinf(-yold);
                float xa = m[0] * cs - m[2] * sn;      /* sigma = +1 */
                float xb = m[0] * cs + m[2] * sn;      /* sigma = -1 */
                g_rot_sign = xa > xb ? 1 : -1;
                logf_("Matrix-Drehsinn bestimmt: %d (Zeile0 %.2f %.2f %.2f, Winkel %.2f)", g_rot_sign, m[0], m[1], m[2], yold);
            }
            if (g_rot_sign) {
                float cs = cosf(d), sn = sinf(d) * g_rot_sign;
                for (int row = 0; row < 3; row++) {
                    float x = m[row * 4 + 0], z = m[row * 4 + 2];
                    m[row * 4 + 0] = x * cs - z * sn; m[row * 4 + 2] = z * cs + x * sn;
                }
            }
            m[12] = *(float*)(c + 0x20); m[13] = *(float*)(c + 0x24); m[14] = *(float*)(c + 0x28);
        }
        if (g_setanim_ok && r->anim >= 0 && r->aseq != t->applied_aseq && anim_valid(c + 0x438, r->anim)) {
            t->applied_aseq = r->aseq;
            t_applying = 1; g_setanim_tramp(c + 0x438, r->anim, r->ablend, r->aloop, 1); t_applying = 0;
            InterlockedIncrement(&g_anim_applied);
        }
        if (InterlockedIncrement(&g_act_applied) % 600 == 1)
            logf_("Gegnerposition uebernommen (%ld): %s Abstand %.0f, Animationen uebernommen %ld, lokal blockiert %ld", g_act_applied, class_name(t->vt), sqrtf(ddx*ddx + ddy*ddy + ddz*ddz), g_anim_applied, g_anim_blocked);
        break;
    }
    ReleaseSRWLockShared(&g_act_lock);
}

/* ---- Gegnerschaden synchronisieren ----
   0x14035D1C0 (von jeder Gegnerklasse pro Tick aufgerufen) verarbeitet den ausstehenden Schaden +0x2D4:
   Leben(+0x2D8) -= (100 - Ruestung) * Schaden / 100, danach Trefferreaktion bzw. Tod.
   Eigener Schaden wird gesendet; empfangener Schaden wird beim naechsten Tick des passenden Gegners
   als ausstehender Schaden eingespeist, damit das Spiel Reaktion und Tod selbst ausloest. */
#define RVA_DAMAGE 0x35D1C0
#define DMG_SITES 0x36A8B4, 0x36E082, 0x36FCA9, 0x371F49, 0x374F3F, 0x377CAC, 0x37B569, 0x37D896, 0x37F858, 0x380EA4, 0x382454, 0x383B6A, 0x3865EB, 0x388E79, 0x38A468, 0x38D041, 0x38EFFD, 0x390CFF, 0x392A40, 0x3934D2, 0x394A09, 0x3965BB, 0x39A37D, 0x39DA09, 0x39F855, 0x3A2D70, 0x3A651D, 0x3A7F89, 0x3A8B89, 0x3AE4F9, 0x3B13D0, 0x3B4233, 0x3B5FB9, 0x3B84FC, 0x3BA8C9, 0x3BD4B4, 0x3BFB2E
typedef struct { uint32_t vt; float sx, sy, sz, amount; int32_t hit[3]; ULONGLONG t; int st; } dmgq_t;
#define DMGQ_MAX 64
static dmgq_t g_dmgq[DMGQ_MAX]; static volatile LONG g_dmgq_n;
static LONG g_dmg_sent, g_dmg_applied;
static void kill_add(const coop_ev_t* e) {   /* Netz-Thread: beim Partner endgueltig tot -> Kill-Liste (auch anderes Level / hier noch nicht aktiv) */
    AcquireSRWLockExclusive(&g_act_lock);
    for (int i = 0; i < g_kill_n; i++) {
        kill_t* k = &g_kill[i]; float dx = k->sx - e->sx, dy = k->sy - e->sy, dz = k->sz - e->sz;
        if (k->vt == e->vt && k->lvl == e->level && dx*dx + dy*dy + dz*dz < 32.0f * 32.0f) { ReleaseSRWLockExclusive(&g_act_lock); return; }
    }
    if (g_kill_n >= KILL_MAX) { memmove(g_kill, g_kill + 1, (KILL_MAX - 1) * sizeof *g_kill); g_kill_n = KILL_MAX - 1; }
    kill_t* k = &g_kill[g_kill_n++]; k->vt = e->vt; k->lvl = e->level; k->sx = e->sx; k->sy = e->sy; k->sz = e->sz;
    int n = g_kill_n;
    ReleaseSRWLockExclusive(&g_act_lock);
    logf_("Kill-Liste: %s im Level %u beim Partner gestorben (%d Eintraege)", class_name(e->vt + g_base - 0x140000000ull), e->level, n);
}
static void dmgq_add(const coop_ev_t* e) {   /* Netz-Thread */
    AcquireSRWLockExclusive(&g_act_lock);
    ULONGLONG now = GetTickCount64();
    int n = g_dmgq_n, w = 0;
    for (int i = 0; i < n; i++)
        if (now - g_dmgq[i].t < 30000) g_dmgq[w++] = g_dmgq[i];
        else logf_("Gegnerschaden verworfen (Gegner nicht aktiv): %s %.1f", class_name(g_dmgq[i].vt + g_base - 0x140000000ull), g_dmgq[i].amount);
    if (w < DMGQ_MAX) { dmgq_t* q = &g_dmgq[w++]; q->vt = e->vt; q->sx = e->sx; q->sy = e->sy; q->sz = e->sz; q->amount = e->amount; memcpy(q->hit, e->hit, 12); q->t = now; q->st = (int)(e->kind >> 8) - 1; }

    g_dmgq_n = w;
    ReleaseSRWLockExclusive(&g_act_lock);
}
static void* hook_fire(void* src, void* b, void* c, void* d, void* e, void* f, void* g, void* h) {
    if (g_puppets_on && src) {
        for (int i = 0; i < g_nactors; i++) {
            actor_t* t = &g_actors[i];
            if (t->frozen && !t->own && *(void**)(t->obj + 0x1A8) == src) {
                if (InterlockedIncrement(&g_fire_blocked) % 20 == 1) logf_("Geschoss eines fremden Gegners unterdrueckt (%ld): %s", g_fire_blocked, class_name(t->vt));
                return NULL;
            }
        }
    }
    int statue = !t_ghost_fire && trap_statue_src(src);
    if (g_dlog && !t_ghost_fire && !g_is_host && g_have_peer) {   /* Diagnose: Herkunft fremder Schuesse beim Gast */
        static LONG nd; char* me = *(char* volatile*)(g_base + RVA_PLAYER_GLOBAL);
        int mine = me && src == *(void**)(me + 0x1A8);
        if (!mine && statue != 2 && InterlockedIncrement(&nd) < 20) {
            const char* cn = "?"; for (int i = 0; i < g_ntraps; i++) if (g_traps_handle(i) == src) { cn = "Falle"; break; }
            logf_("DIAG Schuss beim Gast: Quelle %p Waffe %d Statue=%d (%s) von %p", src, (int)(intptr_t)c, statue, cn, (void*)((uintptr_t)__builtin_return_address(0) - g_base + 0x140000000ull));
        }
    }
    if (statue && !g_is_host && g_have_peer && d) {   /* Gast: kam von dieser Stelle zuletzt ein Host-Statuenschuss, kommt dieser auch vom Host */
        const float* pp = (const float*)d; ULONGLONG now = GetTickCount64();
        for (int i = 0; i < 16; i++) { hshot_t* h = &g_hshot[i];
            if (h->t && now - h->t < 10000 && fabsf(h->x - pp[0]) < 200.0f && fabsf(h->y - pp[1]) < 200.0f && fabsf(h->z - pp[2]) < 200.0f) { statue = 2; break; } }
    }
    if (statue == 2 && !g_is_host && g_have_peer) {   /* Gast: Statuenschuesse kommen vom Host */
        if (InterlockedIncrement(&g_statue_supp) % 20 == 1) logf_("Eigener Statuenschuss unterdrueckt (%ld), kommt vom Host", g_statue_supp);
        return NULL;
    }
    void* p = g_orig_fire(src, b, c, d, e, f, g, h);
    if (p && statue && g_is_host && g_have_peer) {
        coop_ev_t ev = {0}; ev.kind = 6; ev.level = g_local_level; ev.vt = (uint32_t)(intptr_t)c | 0x100u;
        const float* pp = (const float*)d; const float* dd = (const float*)e; int a6 = (int)(intptr_t)f;
        if (pp && dd) { ev.sx = pp[0]; ev.sy = pp[1]; ev.sz = pp[2]; memcpy(ev.hit, dd, 12); memcpy(&ev.amount, &a6, 4); ev_push_raw(&ev); }
        return p;
    }
    if (p && !t_ghost_fire) {
        int k = ghost_has((char*)p); if (k >= 0) g_gproj[k] = NULL;   /* Speicher wiederverwendet: echtes Geschoss */
        { static uint64_t seenw; int w = (int)(intptr_t)c & 63; if (!(seenw >> w & 1)) { seenw |= 1ull << w; logf_("DIAG eigener Schuss Waffe %d: %s von %llx", (int)(intptr_t)c, class_name(*(uintptr_t*)p), (unsigned long long)((uintptr_t)__builtin_return_address(0) - g_base + 0x140000000ull)); } }
        /* Folgegeschosse (z. B. Calabash-Explosion) entstehen ohne Quelle an der Position eines Geschosses:
           nicht senden (der Partner erzeugt sie aus seinem eigenen Geister-Geschoss), Kinder von Geistern sind selbst Geister */
        char* par = (!src && d) ? (char*)d - 8 : NULL; int child = 0;
        if (par && readable(par, 0x80)) { const char* cn = class_name(*(uintptr_t*)par); if (cn && strstr(cn, "Projectile")) child = 1; }
        if (child) {
            if (ghost_has(par) >= 0) { int w = g_ghost_w; g_gproj[w & 63] = (char*)p; g_ghost_w = w + 1; }
        } else if (g_have_peer) {
            uintptr_t ra = (uintptr_t)__builtin_return_address(0) - g_base;
            char* me = *(char* volatile*)(g_base + RVA_PLAYER_GLOBAL);
            if (src) ghost_fire_sent(src, (int)(intptr_t)c, (const float*)d, (const float*)e, (int)(intptr_t)f);
            else if (me && ra >= 0x460000 && ra < 0x480000)   /* eigener Wurf ohne Quelle (Calabash) */
                ghost_fire_sent(*(void**)(me + 0x1A8), (int)(intptr_t)c, (const float*)d, (const float*)e, (int)(intptr_t)f);
        }
    }
    return p;
}
static void hook_dmg(char* a) {
    float pend = *(float*)(a + 0x2D4);
    if (pend == 0.0f && g_dmgq_n == 0) { g_orig_dmg(a); return; }
    float hp0 = *(float*)(a + 0x2D8);
    int32_t hit[3]; memcpy(hit, a + 0x364, 12);
    int inj = 0, inj_st = -1; actor_t act = {0}; int known = 0;
    AcquireSRWLockExclusive(&g_act_lock);
    for (int i = 0; i < g_nactors; i++) if (g_actors[i].obj == a) { act = g_actors[i]; known = 1; break; }
    int st0 = *(int*)(a + 0x300);   /* 0 = tot (Leiche): Treffer laesst sie zerplatzen */
    if (known && pend == 0.0f && (hp0 > 0.0f || st0 == 0)) {
        uint32_t vt = (uint32_t)(act.vt - g_base + 0x140000000ull);
        for (int i = 0; i < g_dmgq_n; i++) {
            dmgq_t* q = &g_dmgq[i];
            float dx = q->sx - act.sx, dy = q->sy - act.sy, dz = q->sz - act.sz;
            if (q->vt == vt && dx*dx + dy*dy + dz*dz < 32.0f * 32.0f) {
                *(float*)(a + 0x2D4) = q->amount; memcpy(a + 0x364, q->hit, 12); inj = 1; inj_st = q->st;
                g_dmgq[i] = g_dmgq[--g_dmgq_n];
                break;
            }
        }
    }
    ReleaseSRWLockExclusive(&g_act_lock);
    g_orig_dmg(a);
    float hp1 = *(float*)(a + 0x2D8);
    if (inj) {
        *(float*)(a + 0x2D4) = 0.0f;
        InterlockedIncrement(&g_dmg_applied);
        logf_("Partner-Schaden angewendet: %s Leben %.1f -> %.1f, Zustand %d (beim Partner %d)", class_name(act.vt), hp0, hp1, *(int*)(a + 0x300), inj_st);
        if (inj_st == 0 && *(int*)(a + 0x300) != 0) {   /* beim Partner gestorben, hier nur betaeubt: in den naechsten Ticks nachtoeten */
            AcquireSRWLockExclusive(&g_act_lock);
            for (int i = 0; i < g_nactors; i++) if (g_actors[i].obj == a) { g_actors[i].must_die = 1; break; }
            ReleaseSRWLockExclusive(&g_act_lock);
            logf_("Gegner beim Partner tot, hier betaeubt: wird nachgetoetet (Leben %.1f, Zustand %d)", *(float*)(a + 0x2D8), *(int*)(a + 0x300));
        } else if (inj_st > 0 && *(int*)(a + 0x300) == 0 && g_have_peer) {   /* hier gestorben, beim Partner nur betaeubt: Partner soll nachtoeten */
            int32_t z[3] = { 0, 0, 0 };
            ev_push((uint32_t)(act.vt - g_base + 0x140000000ull), act.sx, act.sy, act.sz, 0.0f, z, 0);
            logf_("Gegner hier gestorben, beim Partner betaeubt (%d): Partner toetet nach", inj_st);
        }
    } else if (pend != 0.0f && known && ((hp0 > 0.0f && hp1 < hp0) || st0 == 0) && g_have_peer) {
        ev_push((uint32_t)(act.vt - g_base + 0x140000000ull), act.sx, act.sy, act.sz, pend, hit, *(int*)(a + 0x300));
        InterlockedIncrement(&g_dmg_sent);
        logf_("Eigener Schaden gesendet: %s Leben %.1f -> %.1f (Schaden %.1f, Treffer %d/%d/%d), Zustand %d", class_name(act.vt), hp0, hp1, pend, hit[0], hit[1], hit[2], *(int*)(a + 0x300));
    }
}
typedef void (*jobs_t)(void*);
static jobs_t g_orig_jobs;
static void hook_jobs(void* a) { g_orig_jobs(a); partner_skin_update(); }

/* Spieler-Zeichnung: danach den Partner mit eigenem Slot zeichnen */
static void hook_render_player(void* rend, void* obj, void* r8, void* comp) {
    g_orig_render(rend, obj, r8, comp);
    InterlockedIncrement(&g_rcalls); g_last_render_t = GetTickCount64();
    if (!g_pslot || g_frame_counter - g_pready_frame > 1 || !comp) return;
    if (GetTickCount64() - g_player_since_g < 3000) return;   /* nicht direkt nach dem Laden eines Levels */
    char* pc = (char*)comp;
    int alt = *(size_t*)(pc + 0x188) != g_pstream_n;
    if (alt && !(g_alt_model && g_alt_skel && g_alt_form == (int)g_remote.pad[2] && g_alt_ep == (LONG)g_level_epoch)) return;
    static char pc2[0x200];
    memcpy(pc2, pc, 0x1A0);
    *(float**)(pc2 + 0x180) = g_pstream;
    if (alt) {
        size_t c8 = g_remote.pose_pad; if (!c8 || c8 > g_pstream_n) c8 = g_pstream_n;
        *(size_t*)(pc2 + 0xC8) = c8; *(size_t*)(pc2 + 0xE0) = g_pstream_n - c8; *(size_t*)(pc2 + 0x188) = g_pstream_n;
    }
    {   /* Knochenpositionen (+0x40) fuer die Sichtbarkeitspruefung auf den Partner setzen */
        static char* fb; static size_t fb_n;
        size_t nb = *(size_t*)(pc2 + 0xC8);
        if (nb && nb <= g_pstream_n) {
            if (fb_n < nb) { if (fb) _aligned_free(fb); fb = (char*)_aligned_malloc(nb * 0x180, 16); fb_n = fb ? nb : 0; if (fb) memset(fb, 0, nb * 0x180); }
            if (fb) {
                for (size_t i = 0; i < nb; i++) memcpy(fb + i * 0x180 + 0x40, g_pstream + i * 16 + 4, 12);
                *(char**)(pc2 + 0xC0) = fb;
            }
        }
    }
    *(uint16_t*)(pc2 + 0x198) = g_pslot;
    InterlockedIncrement(&g_rdraws);
    if (alt) {
        char* o = (char*)obj; void* m0 = *(void**)(o + 0x118); void* t0 = *(void**)(o + 0x110);
        *(void**)(o + 0x118) = g_alt_model; if (g_alt_tex) *(void**)(o + 0x110) = g_alt_tex;   /* nie NULL: 0x14034F460 liest Texturen ohne Pruefung */
        g_orig_render(rend, obj, g_alt_skel ? g_alt_skel : r8, pc2);   /* r8 = Skelett (Spieler+0x1D0E0): Knotenzuordnung +0x90/+0x98 */
        *(void**)(o + 0x118) = m0; *(void**)(o + 0x110) = t0;
        return;
    }
    g_orig_render(rend, obj, r8, pc2);
}

static void game_tick_inner(void);
/* Teleport zum Partner (Taste coopmod.ini teleport_taste, Standard F8), nur im selben Level.
   0x140460E40(Spieler, Position, Sektor) setzt Position, Sektor (+0xD4) und Kamera wie beim Spiel-Warp. */
static const char g_hp_cvname[] = "coop_gegner_leben";
static const char* hp_label(void); static void hp_btn_text(void);
static void hp_set(int pct, int send) {
    if (pct < 25) pct = 25; if (pct > 500) pct = 500;
    g_hp_pct = pct;
    snprintf(g_osd, sizeof g_osd, "%s: %d %%", hp_label(), pct); hp_btn_text(); g_osd_until = GetTickCount64() + 3000;
    logf_("Gegner-Leben auf %d %% gesetzt%s", pct, send ? ", an Partner gesendet" : " (vom Partner)");
    if (send && g_have_peer) { coop_ev_t e = {0}; e.kind = 13; e.level = g_local_level; e.vt = (uint32_t)pct; ev_push_raw(&e); }
    if (send) { char ini[MAX_PATH], v[16]; snprintf(ini, sizeof ini, "%scoopmod.ini", g_dir); snprintf(v, sizeof v, "%d", pct); WritePrivateProfileStringA("coop", "gegner_leben", v, ini); }
}
static void hp_sync_host(void) {   /* Host gibt beim Verbinden seine Einstellung vor */
    static uint32_t done;
    if (!g_is_host || !g_have_peer || !g_peer_sess || done == g_peer_sess) return;
    done = g_peer_sess;
    coop_ev_t e = {0}; e.kind = 13; e.level = g_local_level; e.vt = (uint32_t)g_hp_pct; ev_push_raw(&e);
    logf_("Gegner-Leben %d %% an Gast gesendet", g_hp_pct);
}
static void hp_keys(void) {
    static int wd, wu;
    int dn = g_hp_key_dn > 0 && g_hp_key_dn < 0xFF && (GetAsyncKeyState(g_hp_key_dn) & 0x8000);
    int up = g_hp_key_up > 0 && g_hp_key_up < 0xFF && (GetAsyncKeyState(g_hp_key_up) & 0x8000);
    int pd = dn && !wd, pu = up && !wu; wd = dn; wu = up;
    if (!pd && !pu) return;
    DWORD pid = 0; HWND fg = GetForegroundWindow(); if (fg) GetWindowThreadProcessId(fg, &pid);
    if (pid != GetCurrentProcessId()) return;
    hp_set(g_hp_pct + (pu ? 25 : -25), 1);
}
/* Test-Tasten (nur im aktiven Fenster): Strg+F11 = alle vier Gads, Strg+F12 = naechstes Secret.
   Die normale Flag-/Secret-Abgleichung schickt das dann an den Partner. */
static char* flag_mgr(int* nb);
static void test_keys(void) {
    static int w11, w12;
    int ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
    int k11 = ctrl && (GetAsyncKeyState(VK_F11) & 0x8000), k12 = ctrl && (GetAsyncKeyState(VK_F12) & 0x8000);
    int p11 = k11 && !w11, p12 = k12 && !w12; w11 = k11; w12 = k12;
    if (!p11 && !p12) return;
    DWORD pid = 0; HWND fg = GetForegroundWindow(); if (fg) GetWindowThreadProcessId(fg, &pid);
    if (pid != GetCurrentProcessId()) return;
    char* me = *(char* volatile*)(g_base + RVA_PLAYER_GLOBAL);
    if (!me || in_main_menu(me)) return;
    if (p11) {
        int nb; char* mgr = flag_mgr(&nb); if (!mgr) return;
        void** vt = *(void***)mgr;
        for (int i = 0x43; i <= 0x46; i++) ((void (*)(char*, int))vt[1])(mgr, i);
        ((void (*)(char*))(g_base + 0x459C00))(me);
        snprintf(g_osd, sizeof g_osd, "Test: alle Gads erhalten"); g_osd_until = GetTickCount64() + 3000;
        logf_("Test: alle Gads gesetzt (CF_GOTTOUCHGAD..CF_GOTPOIGNE), Kraefte neu berechnet");
    } else {
        uint32_t* sp = (uint32_t*)(g_base + 0xF9C1E8); int b = 0;
        while (b < 32 && ((*sp >> b) & 1)) b++;
        if (b < 32) *sp |= 1u << b;
        snprintf(g_osd, sizeof g_osd, "Test: Secret %d gesetzt", b); g_osd_until = GetTickCount64() + 3000;
        logf_("Test: Secret-Bit %d gesetzt (jetzt %08x)", b, *sp);
    }
}
static void alt_form_tick(void) {   /* Spiel-Thread: Modell der Partner-Gestalt laden, wenn sie von der eigenen abweicht */
    char* me = *(char* volatile*)(g_base + RVA_PLAYER_GLOBAL);
    if (!me || in_main_menu(me) || !g_remote.has_player || GetTickCount64() - g_player_since_g < 3000) return;
    int rf = g_remote.pad[2], mf = *(int*)(me + 0x1D184);
    if (rf == mf || rf < 0 || rf >= 12) return;
    if (g_alt_form == rf && g_alt_ep == (LONG)g_level_epoch) return;
    static int tried_form = -1; static LONG tried_ep = -2;
    if (tried_form == rf && tried_ep == (LONG)g_level_epoch) return;   /* hoechstens einmal je Gestalt und Level versuchen */
    tried_form = rf; tried_ep = (LONG)g_level_epoch;
    const char* msh = *(const char**)(g_base + 0x6B7460 + rf * 0x18);
    const char* tex = *(const char**)(g_base + 0x6B7460 + rf * 0x18 + 0x10);
    uint8_t notex = *(uint8_t*)(g_base + 0x6B7448 + rf);
    if (!msh) return;
    const char* skn = *(const char**)(g_base + 0x6B7460 + rf * 0x18 + 8);
    /* wie 0x140459250: Netz (+0x108, Lader 0x140336110) und Skelett (Lader 0x1403379E0) laden und verknuepfen, dann Zeichenmodell */
    void* rm0 = ((void* (*)(void))(g_base + 0x2E27F0))();
    void* mesh = ((void* (*)(void*, const char*, void*))(g_base + 0x2E0D20))(rm0, msh, (void*)(g_base + 0x336110));
    void* sk = skn ? ((void* (*)(void*, const char*, void*))(g_base + 0x2E0D20))(rm0, skn, (void*)(g_base + 0x3379E0)) : NULL;
    if (mesh && sk) {
        ((void (*)(void*, void*))(g_base + 0x3310B0))(sk, mesh);
        ((void (*)(void*, void*))(g_base + 0x330BD0))(sk, mesh);
    }
    logf_("Partner-Gestalt %d: Netz %p, Skelett %p (%s)", rf, mesh, sk, skn ? skn : "-");
    struct { char* p; size_t len, cap; } str;
    str.p = ((char* (*)(size_t))(g_base + 0x5FF330))(0x20); if (!str.p) return;
    memset(str.p, 0, 0x20); str.len = 0; str.cap = 0x20;
    ((void (*)(void*, const char*, size_t))(g_base + 0x1A6610))(&str, msh, strlen(msh));
    void* model = ((void* (*)(void*, void*))(g_base + 0x4AA870))(&str, mesh);
    ((void (*)(void*))(g_base + 0x5FF2FC))(str.p);
    if (!model) { logf_("Partner-Gestalt %d: Modell %s nicht geladen", rf, msh); return; }
    InterlockedIncrement((LONG*)((char*)model + 0x30));
    void* t = NULL; char sdir[64];
    if (notex || !tex) {   /* Shadow-Man-Gestalten: Texturen je nach Gad-Stufe, wie 0x140459D50 */
        unsigned g = *(unsigned*)((char* (*)(void))(g_base + RVA_GAMEFLAGS_GET))(); if (g > 7) g = 0;
        snprintf(sdir, sizeof sdir, rf == 11 ? "anims/ns_shad/beta/tga/gad%u/" : "anims/ns_shad/tga/gad%u/", g);
        tex = sdir;
    }
    {
        void* rm = ((void* (*)(void))(g_base + 0x2E27F0))();
        t = ((void* (*)(void*, const char*, void*))(g_base + 0x2E0D20))(rm, tex, (void*)(g_base + 0x34F750));
    }
    g_alt_tex = t; g_alt_skel = sk; g_alt_model = model; g_alt_ep = (LONG)g_level_epoch; g_alt_form = rf;
    logf_("Partner-Gestalt %d (hier %d): Modell %s geladen%s%s", rf, mf, msh, t ? ", Texturen " : "", t ? tex : "");
}
/* ---- Menuepunkt "Gegner-Leben" unter Optionen > Spiel ----
   Eigene Konsolenvariable coop_gegner_leben (Konstruktor 0x1401B7CE0), nur in die Hash-Tabelle des
   Variablen-Managers (0x140F636F8) eingehaengt, nicht in die Liste (deren Laenge ist der Hash-Teiler).
   Die Seite "Spiel" (0x140CD41C0) bekommt einen Aufbau-Rueckruf (+0x40), der einen Schieberegler einfuegt. */
static char g_hpcv[0x100] __attribute__((aligned(16))); static int g_hpcv_ok;
static const char* g_hpstep[6] = { "25" };
static void hp_cvar_make(void) {
    if (g_hpcv_ok) return;
    char* mgr = (char*)(g_base + 0xF636F8);
    ((void* (*)(void*, const char*))(g_base + 0x1B6BE0))(mgr, "r_fov");   /* baut die Hash-Tabelle, falls noch nicht geschehen */
    if (!*(void**)(mgr + 0x18) || !*(void**)(mgr + 8)) return;
    void* tail = *(void**)(mgr + 8); uint32_t cnt = *(uint32_t*)(mgr + 0x10);
    char def[16]; snprintf(def, sizeof def, "%d", g_hp_pct);
    static char defs[16]; memcpy(defs, def, sizeof defs);
    ((void* (*)(void*, const char*, const char*, const char*, int, float, float, int, void*))(g_base + 0x1B7CE0))
        (g_hpcv, g_hp_cvname, defs, "Coop: enemy health in percent", 0, 0.0f, 500.0f, 1, NULL);
    *(void**)(mgr + 8) = tail; *(uint32_t*)(mgr + 0x10) = cnt; *(void**)((char*)tail + 0x30) = NULL;   /* Liste unveraendert lassen */
    uint32_t h = *(uint32_t*)(g_hpcv + 0x40); void** bk = *(void***)(mgr + 0x18);
    *(void**)(g_hpcv + 0x38) = bk[h % cnt]; bk[h % cnt] = g_hpcv;
    g_hpcv_ok = 1;
    logf_("Menue: Variable coop_gegner_leben angelegt (%s)", ((void* (*)(void*, const char*))(g_base + 0x1B6BE0))(mgr, "coop_gegner_leben") == g_hpcv ? "gefunden" : "NICHT gefunden");
}
static float hp_cvar_get(void) { return ((float (*)(void*, int))(g_base + 0x1B8540))(g_hpcv, 0); }
static void hp_cvar_set(int v) { ((void (*)(void*, float, int, int))(g_base + 0x1B6990))(g_hpcv, (float)v, 0, *(int*)(g_base + 0xD83890)); }
static const char* hp_label(void) {   /* Sprache des Spiels (g_language, 0x140D851F0), sonst Windows-Sprache */
    const char* lang = NULL;
    char** v = *(char***)(g_base + 0xD851F0 + 0x60);
    if (v && *v && **v) lang = *v;
    int id = lang ? 0 : (GetUserDefaultUILanguage() & 0x3FF);
    if ((lang && !_strnicmp(lang, "ger", 3)) || (lang && !_strnicmp(lang, "deu", 3)) || id == 0x07) return "Gegner-Leben (Koop)";
    if ((lang && !_strnicmp(lang, "fre", 3)) || (lang && !_strnicmp(lang, "fra", 3)) || id == 0x0C) return "Vie des ennemis (coop)";
    if ((lang && !_strnicmp(lang, "ita", 3)) || id == 0x10) return "Vita dei nemici (coop)";
    if ((lang && !_strnicmp(lang, "spa", 3)) || (lang && !_strnicmp(lang, "esp", 3)) || id == 0x0A) return "Vida de enemigos (coop)";
    return "Enemy Health (Co-op)";
}
static char g_hp_btn[80];
static void hp_btn_text(void) { snprintf(g_hp_btn, sizeof g_hp_btn, "%s: %d%%", hp_label(), g_hp_pct); }
static void hp_btn_press(int a) { (void)a; int v = g_hp_pct + 25; if (v > 500) v = 25; hp_set(v, 1); if (g_hpcv_ok) hp_cvar_set(v); hp_btn_text(); }
static void hp_insert(char* page, const char* before, int button) {
    hp_cvar_make();
    if (!g_hpcv_ok) return;
    hp_cvar_set(g_hp_pct);
    char** arr = (char**)(page + 0x18); uint32_t cap = *(uint32_t*)(page + 0x20), n = *(uint32_t*)(page + 0x24);
    for (uint32_t i = 0; i < n; i++) if (*(const char**)(*arr + i * 0x58 + 0x20) == g_hp_cvname || *(const char**)(*arr + i * 0x58) == g_hp_btn) { hp_btn_text(); if (!button) *(const char**)(*arr + i * 0x58) = hp_label(); return; }
    if (n + 1 >= cap) { ((void (*)(void*, uint32_t))(g_base + 0x412F10))(arr, cap + 1); cap = *(uint32_t*)(page + 0x20); }
    if (n + 1 > cap || !*arr) return;
    uint32_t at = n;
    for (uint32_t i = 0; i < n; i++) { const char* l = *(const char**)(*arr + i * 0x58); if (l && !strcmp(l, before)) { at = i; break; } }
    memmove(*arr + (at + 1) * 0x58, *arr + at * 0x58, (n - at) * 0x58);
    char* it = *arr + at * 0x58; memset(it, 0, 0x58);
    if (button) {   /* Pausenmenue: zentrierter Knopf "Name: 100%", jeder Druck +25 % (nach 500 wieder 25) */
        hp_btn_text();
        *(const char**)(it + 0x00) = g_hp_btn; *(void**)(it + 0x10) = (void*)hp_btn_press; *(int*)(it + 0x18) = -1;
        *(uint32_t*)(page + 0x24) = n + 1;
        logf_("Menue: Knopf Gegner-Leben eingefuegt (Position %u von %u)", at, n + 1);
        return;
    }
    *(const char**)(it + 0x00) = hp_label();
    *(int*)(it + 0x18) = 1;                       /* Schieberegler */
    *(const char**)(it + 0x20) = g_hp_cvname;
    *(void**)(it + 0x28) = (void*)g_hpstep;      /* Schrittweite als Text */
    *(float*)(it + 0x38) = 0.0f; *(float*)(it + 0x3C) = 500.0f;   /* 0..500 in 20 Schritten = genau 25er; unter 25 wird auf 25 gesetzt */
    *(int*)(it + 0x40) = 2; *(float*)(it + 0x44) = 100.0f;
    *(uint32_t*)(page + 0x24) = n + 1;
    logf_("Menue: Punkt Gegner-Leben eingefuegt (Position %u von %u, vor %s)", at, n + 1, before);
}
static void __fastcall hp_page_build(char* page) { hp_insert(page, "$m_go_back", 0); }
static void (*g_pause_build_orig)(char*);
static void __fastcall hp_pause_build(char* page) { g_pause_build_orig(page); hp_insert(page, "$m_return_title", 1); }
static void hp_menu_tick(void) {
    static int hooked;
    if (!hooked) {
        void** cb = (void**)(g_base + 0xCD41C0 + 0x40);
        if (*cb == NULL) { *cb = (void*)hp_page_build; logf_("Menue: Aufbau-Rueckruf fuer Seite Spiel gesetzt"); }
        else logf_("Menue: Seite Spiel hat schon einen Rueckruf %p, kein Menuepunkt", *cb);
        void** pb = (void**)(g_base + 0xCD4DC0 + 0x40);   /* Pausenmenue (Esc), Aufbau 0x14040F060 */
        if (*pb == (void*)(g_base + 0x40F060)) { g_pause_build_orig = (void (*)(char*))*pb; *pb = (void*)hp_pause_build; logf_("Menue: Pausenmenue erweitert"); }
        else logf_("Menue: Pausenmenue-Rueckruf unerwartet %p", *pb);
        hooked = 1;
    }
    if (!g_hpcv_ok) return;
    static int last = -1;
    int v = (int)(hp_cvar_get() + 0.5f); v = (v + 12) / 25 * 25; if (v > 500) v = 500;
    if (last < 0) last = g_hp_pct;
    if (v != g_hp_pct && v != last) { hp_set(v, 1); if (g_hp_pct != v) hp_cvar_set(g_hp_pct); }   /* im Menue geaendert */
    else if (v != g_hp_pct) hp_cvar_set(g_hp_pct);         /* per Taste oder vom Partner geaendert */
    last = g_hp_pct;
}
static void tp_tick(ULONGLONG now) {
    hp_keys(); hp_sync_host(); hp_menu_tick(); alt_form_tick();
    static int was; static ULONGLONG last;
    if (g_tp_key <= 0 || g_tp_key > 0xFE) return;
    int down = (GetAsyncKeyState(g_tp_key) & 0x8000) != 0;
    int press = down && !was; was = down;
    if (!press) return;
    DWORD pid = 0; HWND fg = GetForegroundWindow(); if (fg) GetWindowThreadProcessId(fg, &pid);
    if (pid != GetCurrentProcessId()) return;   /* beide Spiele laufen evtl. auf einem PC: nur das aktive Fenster */
    if (now - last < 2000) return;
    char* me = *(char* volatile*)(g_base + RVA_PLAYER_GLOBAL);
    if (!me || in_main_menu(me) || now - g_player_since_g < 3000) return;
    float x, y, z;
    if (!partner_pos(&x, &y, &z)) { logf_("Teleport: Partner nicht im selben Level oder nicht verbunden"); con_print("Teleport: Partner nicht im selben Level"); return; }
    uint16_t sec; memcpy(&sec, g_remote.pad, 2);
    float pos[3] = { x, y + 10.0f, z };
    last = now;
    ((void (*)(char*, float*, int))(g_base + 0x460E40))(me, pos, (int)sec);
    logf_("Teleport zum Partner: (%.0f %.0f %.0f) Sektor %u", x, y, z, sec);
}
static volatile int g_in_tick;
static void game_tick(void) {
    if (g_in_tick) return;   /* keine Wiedereintritte (z. B. waehrend Dialogen) */
    g_in_tick = 1;
    game_tick_inner();
    g_in_tick = 0;
}

/* Diagnose (coopmod.ini: [coop] diag_dump=1): Spielerobjekt 15 s lang 10x pro Sekunde in coopmod_anim.bin schreiben */
static void diag_dump_player(void) {
    static int state; static ULONGLONG t0, next; static FILE* f; static int count;
    if (state == 2) return;
    char* p = *(char* volatile*)(g_base + RVA_PLAYER_GLOBAL);
    ULONGLONG now = GetTickCount64();
    if (state == 0) {
        if (!p || in_main_menu(p)) return;
        if (!t0) { t0 = now; logf_("Diagnose: Aufnahme startet in 5 Sekunden."); return; }
        if (now - t0 < 5000) return;
        char path[MAX_PATH]; snprintf(path, sizeof path, "%scoopmod_anim_%s.bin", g_dir, g_is_host ? "host" : "gast");
        f = fopen(path, "wb"); if (!f) { state = 2; return; }
        logf_("Diagnose: Aufnahme laeuft (15 s)."); state = 1; next = now;
    }
    if (now < next) return;
    next += 100;
    if (!p || !readable(p, PLAYER_SIZE)) return;
    uint64_t hdr[2] = { now - t0, (uint64_t)p }; fwrite(hdr, 8, 2, f); fwrite(p, 1, PLAYER_SIZE, f);
    if (++count >= 150) { fclose(f); state = 2; logf_("Diagnose: Aufnahme fertig."); }
}


/* ---- Fortschritt: SaveManager (kexShadowManSaveManagerLocal, statisch bei 0x140F9C680) ----
   Tabelle ab +0x90, Eintraege 0x18 Byte { float x,y,z; int level; int typ; int zustand }, Anzahl +0xC090 (max 0x800).
   Hier merkt sich das Spiel getoetete Gegner, eingesammelte Gegenstaende usw. (Schluessel = Typ + Position + Level).
   Abgleich: Tabelle regelmaessig mit Schattenkopie vergleichen, Aenderungen senden, empfangene direkt eintragen. */
#define RVA_SAVEMGR 0xF9C680
typedef struct { float x, y, z; int32_t lvl, type, state; } save_ent_t;
static void live_request(const save_ent_t* k, int liveval);
static struct { int type; float x, y, z; char* obj; ULONGLONG t; } g_setobj[16]; static int g_setobj_n;   /* zuletzt per Objekt gesetzte Zustaende */
static int setobj_live(const save_ent_t* k) {   /* aktueller Wert +0x120 des Objekts, das den Eintrag gesetzt hat, +1 (0 = unbekannt) */
    for (int i = 0; i < g_setobj_n; i++)
        if (g_setobj[i].type == k->type && fabsf(g_setobj[i].x - k->x) < 1.0f && fabsf(g_setobj[i].y - k->y) < 1.0f && fabsf(g_setobj[i].z - k->z) < 1.0f
            && GetTickCount64() - g_setobj[i].t < 5000 && readable(g_setobj[i].obj, 0x130)) return *(int*)(g_setobj[i].obj + 0x120) + 1;
    return 0;
}
static save_ent_t g_save_shadow[0x800]; static int g_save_shadow_n = -1;
static CRITICAL_SECTION g_saveq_cs; static int g_saveq_init;
static coop_ev_t g_saveq[256]; static int g_saveq_n;
static LONG g_save_sent, g_save_applied;
/* Vom Partner uebernommene Eintraege 8 s lang schuetzen: ein hier schon geladenes Objekt (z. B. das Seil) schreibt sonst
   seinen alten Zustand zurueck und macht den Fortschritt bei beiden rueckgaengig. */
static struct { save_ent_t e; ULONGLONG t; } g_prot[32]; static int g_prot_n;
static void save_ev_recv(const coop_ev_t* e) {   /* Netz-Thread */
    if (!g_saveq_init) return;
    EnterCriticalSection(&g_saveq_cs);
    if (g_saveq_n < 256) g_saveq[g_saveq_n++] = *e;
    LeaveCriticalSection(&g_saveq_cs);
}
static int save_find(save_ent_t* tab, int n, const save_ent_t* k) {
    for (int i = 0; i < n; i++)
        if (tab[i].type == k->type && tab[i].lvl == k->lvl && fabsf(tab[i].x - k->x) < 1.0f && fabsf(tab[i].y - k->y) < 1.0f && fabsf(tab[i].z - k->z) < 1.0f) return i;
    return -1;
}
static void save_sync_tick(void) {   /* Spiel-Thread */
    if (!g_saveq_init) { InitializeCriticalSection(&g_saveq_cs); g_saveq_init = 1; }
    char* mgr = (char*)(g_base + RVA_SAVEMGR);
    if (*(uintptr_t*)mgr != g_base + 0x706810u) return;   /* Vtable pruefen */
    int64_t* pn = (int64_t*)(mgr + 0xC090);
    save_ent_t* tab = (save_ent_t*)(mgr + 0x90);
    /* 1) empfangene Eintraege anwenden */
    EnterCriticalSection(&g_saveq_cs);
    for (int q = 0; q < g_saveq_n; q++) {
        coop_ev_t* e = &g_saveq[q];
        save_ent_t k = { e->sx, e->sy, e->sz, e->hit[0], (int32_t)e->vt, e->hit[1] };
        int n = (int)*pn; if (n < 0 || n > 0x800) break;
        int i = save_find(tab, n, &k);
        if (i >= 0) { if (tab[i].state == k.state) continue; tab[i].state = k.state; }
        else if (n < 0x800) { tab[n] = k; *pn = n + 1; i = n; }
        else continue;
        InterlockedIncrement(&g_save_applied);
        live_request(&k, e->hit[2]);
        {   int slot = g_prot_n < 32 ? g_prot_n++ : (int)(GetTickCount64() % 32);
            g_prot[slot].e = k; g_prot[slot].t = GetTickCount64(); }
        logf_("Fortschritt vom Partner: Typ %d Level %d Pos (%.0f %.0f %.0f) Zustand %d", k.type, k.lvl, k.x, k.y, k.z, k.state);
        /* Schattenkopie mitziehen, damit es nicht zurueckgesendet wird */
        if (g_save_shadow_n >= 0) {
            int j = save_find(g_save_shadow, g_save_shadow_n, &k);
            if (j >= 0) g_save_shadow[j].state = k.state; else if (g_save_shadow_n < 0x800) g_save_shadow[g_save_shadow_n++] = k;
        }
    }
    g_saveq_n = 0;
    LeaveCriticalSection(&g_saveq_cs);
    /* 2) eigene Aenderungen finden und senden */
    int n = (int)*pn; if (n < 0 || n > 0x800) return;
    if (g_save_shadow_n < 0 || !g_have_peer) { memcpy(g_save_shadow, tab, n * sizeof(save_ent_t)); g_save_shadow_n = n; return; }
    int sent = 0;
    {   /* viele Aenderungen auf einmal = Spielstand geladen/Level gewechselt: nicht senden, nur Schatten neu setzen */
        int changes = 0;
        for (int i = 0; i < n && changes <= 8; i++)
            if (i >= g_save_shadow_n || g_save_shadow[i].type != tab[i].type || g_save_shadow[i].state != tab[i].state ||
                g_save_shadow[i].x != tab[i].x || g_save_shadow[i].z != tab[i].z) changes++;
        if (changes > 8 || n < g_save_shadow_n) {
            logf_("Fortschritt-Tabelle neu eingelesen (%d Eintraege, Laden/Levelwechsel), nichts gesendet.", n);
            memcpy(g_save_shadow, tab, n * sizeof(save_ent_t)); g_save_shadow_n = n; return;
        }
    }
    for (int i = 0; i < n && sent < 32; i++) {
        int j;
        if (i < g_save_shadow_n && g_save_shadow[i].type == tab[i].type && g_save_shadow[i].lvl == tab[i].lvl &&
            g_save_shadow[i].x == tab[i].x && g_save_shadow[i].y == tab[i].y && g_save_shadow[i].z == tab[i].z) j = i;   /* schneller Weg: gleiche Stelle */
        else j = save_find(g_save_shadow, g_save_shadow_n, &tab[i]);
        if (j >= 0 && g_save_shadow[j].state == tab[i].state) continue;
        {   int prot = -1; ULONGLONG nw = GetTickCount64();
            for (int q = 0; q < g_prot_n; q++) if (nw - g_prot[q].t < 8000 && save_find(&g_prot[q].e, 1, &tab[i]) == 0) { prot = q; break; }
            if (prot >= 0 && g_prot[prot].e.state != tab[i].state) {
                logf_("Rueckfall verhindert: Typ %d Pos (%.0f %.0f %.0f) Zustand %d -> bleibt %d (vom Partner)", tab[i].type, tab[i].x, tab[i].y, tab[i].z, tab[i].state, g_prot[prot].e.state);
                tab[i].state = g_prot[prot].e.state;
                if (j >= 0) g_save_shadow[j].state = tab[i].state;
                continue;
            }
        }
        coop_ev_t e = {0};
        e.kind = 1; e.level = g_local_level; e.vt = (uint32_t)tab[i].type; e.sx = tab[i].x; e.sy = tab[i].y; e.sz = tab[i].z;
        e.hit[0] = tab[i].lvl; e.hit[1] = tab[i].state; e.hit[2] = setobj_live(&tab[i]);
        ev_push_raw(&e); sent++; InterlockedIncrement(&g_save_sent);
        logf_("Eigener Fortschritt gesendet: Typ %d Level %d Pos (%.0f %.0f %.0f) Zustand %d", tab[i].type, tab[i].lvl, tab[i].x, tab[i].y, tab[i].z, tab[i].state);
        if (j >= 0) g_save_shadow[j].state = tab[i].state; else if (g_save_shadow_n < 0x800) g_save_shadow[g_save_shadow_n++] = tab[i];
    }
    /* Tabelle wurde verkleinert (Laden/Neustart): Schatten neu aufbauen, alte Eintraege bleiben fuer den Abgleich bekannt */
}
/* Diagnose: Schnappschuesse des statischen Datenbereichs (.data, 0x7EC000, 0x7D8DC8 Byte).
   coop_snap 0 / 1 / 2: 0->1 ohne Aktion (Rauschen), 1->2 mit Aktion; geloggt werden Aenderungen 1->2, die 0->1 nicht hatten. */
static uint8_t* g_snap[3];
#define SNAP_RVA 0x7EC000u
#define SNAP_LEN 0x7D8DC8u
static void diag_snap(int k) {
    if (k < 0 || k > 2) return;
    if (!g_snap[k]) g_snap[k] = (uint8_t*)VirtualAlloc(NULL, SNAP_LEN, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!g_snap[k]) return;
    memcpy(g_snap[k], (void*)(g_base + SNAP_RVA), SNAP_LEN);
    char* mgr = (char*)(g_base + RVA_SAVEMGR);
    logf_("Schnappschuss %d gespeichert (SaveManager-Eintraege %lld)", k, *(int64_t*)(mgr + 0xC090));
    if (k != 2 || !g_snap[0] || !g_snap[1]) return;
    int shown = 0, total = 0;
    for (uint32_t o = 0; o + 4 <= SNAP_LEN; o += 4) {
        uint32_t a0 = *(uint32_t*)(g_snap[0] + o), a1 = *(uint32_t*)(g_snap[1] + o), a2 = *(uint32_t*)(g_snap[2] + o);
        if (a1 == a2 || a0 != a1) continue;
        total++;
        if (shown < 400) {
            shown++;
            logf_("DIFF %08llx: %08x -> %08x  (%d -> %d, %.3f -> %.3f)", (unsigned long long)(0x140000000ull + SNAP_RVA + o), a1, a2, (int)a1, (int)a2, *(float*)&a1, *(float*)&a2);
        }
    }
    logf_("DIFF gesamt: %d geaenderte Stellen", total);
}

/* ---- Welt-Objekte (Pickups usw.) live entfernen ----
   Jedes Pickup ist ein "Knoten": +0x10 Beschreibung (+0x78 Rueckruf), +0x24 Zustand (0x10 = entfernt), +0x30 Objekt
   (Objekt: +0x38 Position, +0xD0 Typ). 0x1403115C0(knoten) verarbeitet ihn pro Frame, 0x140312650(knoten) entfernt ihn.
   Wird lokal ein Knoten entfernt, dessen Objekt einen Speicherstand-Eintrag hat (eingesammelt), geht das an den Partner,
   der den passenden Knoten bei der naechsten Verarbeitung ebenfalls entfernt. */
#define RVA_NODEPROC 0x3115C0
#define RVA_NODEKILL 0x312650
#define RVA_SAVE_GETSTATE 0x33F7B0
#define RVA_LEVELKEY 0x2EA000
#define NODEKILL_PICK_SITES 0x33966E,0x33978F   /* Munition (0x140339530), Lebensenergie (0x1403396A0, Sprung) */
#define NODEKILL_SITES 0x29F5F4,0x29F7B0,0x29F8B2,0x29F9F3,0x2A1789,0x339AB9,0x37793C,0x382528,0x3ED3C9,0x43A056,0x441C4E,0x447119
typedef void (*node_fn_t)(char*);
static node_fn_t g_orig_nodekill, g_nodeproc_tramp;
static int g_nodekill_hooks, g_nodeproc_ok;
typedef struct { int32_t type, lvl; float x, y, z; ULONGLONG t; } noderm_t;
static noderm_t g_noderm[64]; static volatile int g_noderm_n; static SRWLOCK g_noderm_lock = SRWLOCK_INIT;
static __thread int t_nodekill_remote;
static int save_getstate(int type, float* pos) {
    typedef int (*gs_t)(void*, int, float*);
    char* mgr = (char*)(g_base + RVA_SAVEMGR);
    if (*(uintptr_t*)mgr != g_base + 0x706810u) return -1;
    return ((gs_t)(g_base + RVA_SAVE_GETSTATE))(mgr, type, pos);
}
static int level_key(void) { return ((int (*)(int))(g_base + RVA_LEVELKEY))((int)g_local_level); }
static __thread int t_pick;   /* Aufruf aus einem Pickup-Rueckruf ohne Speicherstand (Lebensenergie, Munition) */
static void hook_nodekill(char* node) {
    if (node && !t_nodekill_remote && g_have_peer && *(int*)(node + 0x24) != 0x10) {
        char* obj = *(char**)(node + 0x30);
        if (obj && readable(obj, 0x100)) {
            int st = save_getstate(*(int*)(obj + 0xD0), (float*)(obj + 0x38));
            if (st != -1 || t_pick) {
                coop_ev_t e = {0};
                e.kind = 2; e.level = g_local_level; e.vt = (uint32_t)*(int*)(obj + 0xD0);
                e.sx = *(float*)(obj + 0x38); e.sy = *(float*)(obj + 0x3C); e.sz = *(float*)(obj + 0x40); e.hit[0] = level_key(); e.hit[1] = st;
                ev_push_raw(&e);
                logf_("Objekt entfernt, an Partner gesendet: Typ %d Pos (%.0f %.0f %.0f) Zustand %d", e.vt, e.sx, e.sy, e.sz, st);
            }
        }
    }
    g_orig_nodekill(node);
}
static void hook_nodekill_pick(char* node) { t_pick = 1; hook_nodekill(node); t_pick = 0; }
static void node_ev_recv(const coop_ev_t* e) {   /* Netz-Thread */
    AcquireSRWLockExclusive(&g_noderm_lock);
    ULONGLONG now = GetTickCount64(); int w = 0;
    for (int i = 0; i < g_noderm_n; i++) if (now - g_noderm[i].t < 60000) g_noderm[w++] = g_noderm[i];
    if (w < 64) { noderm_t* r = &g_noderm[w++]; r->type = (int32_t)e->vt; r->lvl = e->hit[0]; r->x = e->sx; r->y = e->sy; r->z = e->sz; r->t = now; }
    g_noderm_n = w;
    ReleaseSRWLockExclusive(&g_noderm_lock);
}
/* ---- Toepfe/Faesser (kexShadowManExplodeObject) und Schiebekisten (kexShadowManPushBlock) ----
   Explode: vtable 0x14071F7D0, +0x30 = 0x14042D7D0(obj) zerstoert (Knoten +0x1A8 wird entfernt, Truemmer, Ton).
   PushBlock: vtable 0x140722A98, +0x20 = 0x140444790(obj): +0x20 Position (bewegt), +0x38 Startposition (Schluessel),
   +0x290 Zustand (2/3 = in Bewegung), danach 0x1403330F0/0x140331570(obj) Lage aktualisieren. */
#define RVA_EXPL_VT 0x71F7D0
#define RVA_PUSH_VT 0x722A98
#define RVA_OBJ_RELINK1 0x3330F0
#define RVA_OBJ_RELINK2 0x331570
static node_fn_t g_orig_expl, g_orig_push; static int g_expl_ok, g_push_ok;
static __thread int t_expl_remote;
typedef struct { float x, y, z; ULONGLONG t; } explrm_t;
static explrm_t g_explrm[32]; static volatile int g_explrm_n; static SRWLOCK g_explrm_lock = SRWLOCK_INIT;
typedef struct { float kx, ky, kz, x, y, z; ULONGLONG t; } pushst_t;
static pushst_t g_push[16]; static volatile int g_push_n; static SRWLOCK g_push_lock = SRWLOCK_INIT;
static LONG g_expl_seen, g_push_calls;
static void hook_expl(char* obj) {
    if (!t_expl_remote && g_have_peer) {
        coop_ev_t e = {0}; e.kind = 7; e.level = g_local_level;
        e.sx = *(float*)(obj + 0x38); e.sy = *(float*)(obj + 0x3C); e.sz = *(float*)(obj + 0x40);
        ev_push_raw(&e);
        logf_("Topf/Fass zerstoert, an Partner gesendet: Pos (%.0f %.0f %.0f)", e.sx, e.sy, e.sz);
    }
    g_orig_expl(obj);
}
static void expl_ev_recv(const coop_ev_t* e) {   /* Netz-Thread */
    AcquireSRWLockExclusive(&g_explrm_lock);
    ULONGLONG now = GetTickCount64(); int w = 0;
    for (int i = 0; i < g_explrm_n; i++) if (now - g_explrm[i].t < 60000) g_explrm[w++] = g_explrm[i];
    if (w < 32) { explrm_t* r = &g_explrm[w++]; r->x = e->sx; r->y = e->sy; r->z = e->sz; r->t = now; }
    g_explrm_n = w;
    ReleaseSRWLockExclusive(&g_explrm_lock);
}
static int expl_check(char* node) {   /* aus hook_nodeproc: 1 = zerstoert */
    char* obj = *(char**)(node + 0x30);
    if (!obj || !readable(obj, 0x100) || *(uintptr_t*)obj != g_base + RVA_EXPL_VT) return 0;
    if (InterlockedIncrement(&g_expl_seen) == 1) logf_("Topf/Fass-Objekte werden pro Bild verarbeitet (Abgleich moeglich).");
    if (!g_explrm_n) return 0;
    float* p = (float*)(obj + 0x38); int hit = 0;
    AcquireSRWLockExclusive(&g_explrm_lock);
    for (int i = 0; i < g_explrm_n; i++) {
        explrm_t* r = &g_explrm[i];
        if (fabsf(r->x - p[0]) < 1.0f && fabsf(r->y - p[1]) < 1.0f && fabsf(r->z - p[2]) < 1.0f) { g_explrm[i] = g_explrm[--g_explrm_n]; hit = 1; break; }
    }
    ReleaseSRWLockExclusive(&g_explrm_lock);
    if (!hit) return 0;
    logf_("Topf/Fass vom Partner zerstoert, zerstoere hier: Pos (%.0f %.0f %.0f)", p[0], p[1], p[2]);
    t_expl_remote = 1; g_orig_expl(obj); t_expl_remote = 0;
    return 1;
}
static void push_ev_recv(const coop_ev_t* e) {   /* Netz-Thread */
    float k[3]; memcpy(k, e->hit, 12);
    AcquireSRWLockExclusive(&g_push_lock);
    int i; for (i = 0; i < g_push_n; i++) if (fabsf(g_push[i].kx - k[0]) < 1.0f && fabsf(g_push[i].ky - k[1]) < 1.0f && fabsf(g_push[i].kz - k[2]) < 1.0f) break;
    if (i == g_push_n && g_push_n < 16) g_push_n++;
    if (i < 16) { pushst_t* s = &g_push[i]; s->kx = k[0]; s->ky = k[1]; s->kz = k[2]; s->x = e->sx; s->y = e->sy; s->z = e->sz; s->t = GetTickCount64(); }
    ReleaseSRWLockExclusive(&g_push_lock);
}
static void hook_push(char* obj) {
    float b[3]; memcpy(b, obj + 0x20, 12);
    if (InterlockedIncrement(&g_push_calls) == 1) logf_("Schiebekisten werden pro Bild verarbeitet (Abgleich moeglich).");
    g_orig_push(obj);
    float* p = (float*)(obj + 0x20); float* k = (float*)(obj + 0x38);
    int moved = fabsf(p[0] - b[0]) + fabsf(p[1] - b[1]) + fabsf(p[2] - b[2]) > 0.01f;
    if (moved && g_have_peer) {
        static ULONGLONG ts; static float lx, ly, lz; ULONGLONG now = GetTickCount64();
        int st = *(int*)(obj + 0x290);
        if (now - ts > 80 || (st != 2 && st != 3)) {
            ts = now;
            coop_ev_t e = {0}; e.kind = 8; e.level = g_local_level; e.sx = p[0]; e.sy = p[1]; e.sz = p[2]; memcpy(e.hit, k, 12);
            ev_push_raw(&e);
            if (fabsf(lx - p[0]) + fabsf(lz - p[2]) > 200.0f) { lx = p[0]; ly = p[1]; lz = p[2]; logf_("Schiebekiste bewegt, an Partner gesendet: Pos (%.0f %.0f %.0f)", p[0], p[1], p[2]); }
        }
        return;
    }
    if (!moved && g_push_n > 0) {
        int st = *(int*)(obj + 0x290);
        if (st == 2 || st == 3) return;   /* lokal in Bewegung: nicht eingreifen */
        float tx = 0, ty = 0, tz = 0; int have = 0;
        AcquireSRWLockShared(&g_push_lock);
        for (int i = 0; i < g_push_n; i++) if (fabsf(g_push[i].kx - k[0]) < 1.0f && fabsf(g_push[i].ky - k[1]) < 1.0f && fabsf(g_push[i].kz - k[2]) < 1.0f) { tx = g_push[i].x; ty = g_push[i].y; tz = g_push[i].z; have = 1; break; }
        ReleaseSRWLockShared(&g_push_lock);
        if (!have) return;
        float dx = tx - p[0], dy = ty - p[1], dz = tz - p[2];
        if (fabsf(dx) + fabsf(dy) + fabsf(dz) < 0.05f) return;
        float f = (dx*dx + dy*dy + dz*dz > 600.0f * 600.0f) ? 1.0f : 0.35f;
        p[0] += dx * f; p[1] += dy * f; p[2] += dz * f;
        ((void (*)(char*))(g_base + RVA_OBJ_RELINK1))(obj);
        ((void (*)(char*))(g_base + RVA_OBJ_RELINK2))(obj);
    }
}
static node_fn_t vt_patch(uintptr_t slot, void* hook) {
    uintptr_t* s = (uintptr_t*)slot; node_fn_t o = (node_fn_t)*s;
    DWORD old; VirtualProtect(s, 8, PAGE_READWRITE, &old); *s = (uintptr_t)hook; VirtualProtect(s, 8, old, &old);
    return o;
}
/* ---- Bildschirmtext (Test): Zeichenrueckruf 0x140403C70 (Tabelle 0x14071D890), Textfunktion 0x14029D5E0 auf 640x480-Flaeche ---- */
typedef void (*v0_t)(void);
static v0_t g_orig_txtcb;
typedef void (*txt_t)(void* ctx, void* unused, const char* s, float x, float y, float scale, char flag, float a, float b, uint32_t* c1, uint32_t* c2);
typedef void (*canvas_t)(void* obj, void* font, float w, float h);
/* Zeichenzustand des Spiels sichern/wiederherstellen: Leinwand 0x140EEE170 (+0x08..+0x60) und Renderer-Flags +0x1C40/+0x1C54.
   Ohne das zeichnet das Menue danach mit unserer 640x480-Leinwand (riesiger Tipptext, fehlende Zaehler im Teddy). */
typedef struct { uint8_t obj[0x58]; uint64_t f40; uint32_t f54; float w, h; int ok; } drawstate_t;
static void draw_save(drawstate_t* d) {
    char* obj = (char*)(g_base + 0x7EE170); char* r = *(char**)(g_base + 0xD837F0);
    d->ok = r && readable(r + 0x1C40, 0x30);
    memcpy(d->obj, obj + 8, sizeof d->obj); d->w = *(float*)(obj + 8); d->h = *(float*)(obj + 0xC);
    if (d->ok) { d->f40 = *(uint64_t*)(r + 0x1C40); d->f54 = *(uint32_t*)(r + 0x1C54); }
}
static void draw_restore(const drawstate_t* d) {
    char* obj = (char*)(g_base + 0x7EE170); char* r = *(char**)(g_base + 0xD837F0);
    if (r && d->w > 1.0f && d->h > 1.0f) ((canvas_t)(**(uintptr_t**)obj))(obj, r, d->w, d->h);
    memcpy(obj + 8, d->obj, sizeof d->obj);
    if (d->ok && r) { *(uint64_t*)(r + 0x1C40) = d->f40; *(uint32_t*)(r + 0x1C54) = d->f54; *(uint8_t*)(r + 0x1C68) = 1; }
}
static volatile LONG g_txt_calls;
static void cam_diag(void) {
    static ULONGLONG nx; static int cnt; ULONGLONG now = GetTickCount64();
    if (now < nx || cnt >= 8) return; nx = now + 3000;
    char* cam = ((char* (*)(void))(g_base + 0x2D4870))();
    char* pl = *(char* volatile*)(g_base + RVA_PLAYER_GLOBAL);
    if (!cam || !pl || !readable(cam, 0x2600)) return;
    cnt++;
    float px = *(float*)(pl + 0x20), py = *(float*)(pl + 0x24), pz = *(float*)(pl + 0x28);
    char b[1500]; int o = snprintf(b, sizeof b, "DIAG Kamera %p (Spieler %.0f %.0f %.0f):", cam, px, py, pz); int n = 0;
    for (int off = 8; off < 0x25F0 && o < 1400 && n < 40; off += 4) {
        float* f = (float*)(cam + off);
        float dx = f[0] - px, dy = f[1] - py, dz = f[2] - pz;
        if (f[0] != 0 && dx*dx + dy*dy + dz*dz < 800.0f*800.0f && dx*dx + dy*dy + dz*dz > 1.0f) { o += snprintf(b + o, sizeof b - o, " +%x=(%.0f %.0f %.0f)", off, f[0], f[1], f[2]); n++; off += 8; }
    }
    logf_("%s", b);
    for (int base = 0x500; base < 0x700; base += 0x40) {
        float* f = (float*)(cam + base);
        logf_("  K+%03x: %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f", base,
              f[0],f[1],f[2],f[3],f[4],f[5],f[6],f[7],f[8],f[9],f[10],f[11],f[12],f[13],f[14],f[15]);
    }
    for (int base = 0x9C0; base < 0xA80; base += 0x40) {
        float* f = (float*)(cam + base);
        logf_("  K+%03x: %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f", base,
              f[0],f[1],f[2],f[3],f[4],f[5],f[6],f[7],f[8],f[9],f[10],f[11],f[12],f[13],f[14],f[15]);
    }
}
static void* (*g_orig_hudnext)(void);
static void hook_txtcb(void);
static int text_cur(const char* s, float x, float y, float scale, uint32_t col, const char* where);
/* Schriften des Spiels: 0x140F5EDF0 + i*8 (TTF, 14 Stueck: 0 AmericanTypewriter, 1 Chalkie, 2 CourierNew, 3 CourierNewBold,
   4 CourierBoldBig, 5 Times, 6 TimesBold, 7 TreeFrog, 8 FrontEnd, 9 Harting, 10 Coronet, 11 Ass, 12 SchematicBig, 13 SchematicLil) */

static void* name_font(void) {
    if (g_font_idx >= 0 && g_font_idx < 14) { void* f = *(void**)(g_base + 0xF5EDF0 + g_font_idx * 8); if (f) return f; }
    return *(void**)(g_base + 0xF56BD8);
}
static void font_test(void) {
    void* obj = (void*)(g_base + 0x7EE170); void* font = *(void**)(g_base + 0xD837F0);
    if (!font || !*(void**)obj) return;
    static const char* nm[14] = {"American","Chalkie","Courier","CourierBold","CourierBig","Times","TimesBold","TreeFrog","FrontEnd","Harting","Coronet","Ass","SchemBig","SchemLil"};
    static int logged;
    for (int i = 0; i < 14; i++) {
        void* f = *(void**)(g_base + 0xF5EDF0 + i * 8);
        if (!logged) logf_("Schrift %d (%s): %p", i, nm[i], f);
        if (!f) continue;
        ((canvas_t)(**(uintptr_t**)obj))(obj, font, 640.0f, 480.0f);
        ((void (*)(void*))(g_base + 0x1B3E50))(font);
        ((void (*)(void*))(g_base + 0x17BD40))(font);
        ((void (*)(void*))(g_base + 0x1B3EE0))(font);
        char b[48]; snprintf(b, sizeof b, "%d  Shadow Man  %s", i, nm[i]);
        uint32_t col = 0xFFFFFFFFu;
        ((txt_t)(g_base + 0x29D5E0))(f, NULL, b, 20.0f, 40.0f + i * 28.0f, 0.35f, 1, 1.0f, 1.0f, &col, &col);
    }
    logged = 1;
}

static void* hook_hudnext(void) { hook_txtcb(); if (g_font_test) font_test(); return g_orig_hudnext(); }   /* Aufruf 0x1402E6E26 direkt nach den Bildschirmmeldungen */
static void hook_txtcb(void) {   /* Name ueber dem Kopf des Partners */
    InterlockedIncrement(&g_txt_calls);
    if (g_osd_until && GetTickCount64() < g_osd_until) text_cur(g_osd, 250.0f, 60.0f, 0.45f, 0xFFFFFFFFu, "Meldung");
    if (!g_head_names || !partner_visible()) return;
    char* cam = ((char* (*)(void))(g_base + 0x2D4870))();
    if (!cam || !readable(cam, 0x700)) return;
    /* Kamera: Sichtmatrix Zeilen +0x6B0..+0x6E0 (Zeilenvektor * Matrix), Projektion +0x670 (x) / +0x684 (y), Blick entlang -z */
    const float* V = (const float*)(cam + 0x6B0);
    float px = g_sx, py = g_sy + 140.0f, pz = g_sz;
    float vx = px*V[0] + py*V[4] + pz*V[8] + V[12];
    float vy = px*V[1] + py*V[5] + pz*V[9] + V[13];
    float vz = px*V[2] + py*V[6] + pz*V[10] + V[14];
    float w = -vz; if (w < 20.0f || w > 8000.0f) return;
    float sx = *(float*)(cam + 0x670), sy = *(float*)(cam + 0x684);
    if (!(sx > 0.1f && sx < 10.0f && sy > 0.1f && sy < 10.0f)) return;
    float nx = sx * vx / w, ny = sy * vy / w;
    if (nx < -1.1f || nx > 1.1f || ny < -1.1f || ny > 1.1f) return;
    void* obj = (void*)(g_base + 0x7EE170); void* font = *(void**)(g_base + 0xD837F0); void* ctx = name_font();
    if (!font || !ctx || !*(void**)obj) return;
    char name[16]; EnterCriticalSection(&g_pose_cs); memcpy(name, g_remote.name, 16); LeaveCriticalSection(&g_pose_cs); name[15] = 0;
    if (!name[0]) strcpy(name, g_is_host ? "Gast" : "Host");
    float scale = 0.30f;
    if (w > 1500.0f) scale = 0.30f * 1500.0f / w; if (scale < 0.18f) scale = 0.18f;
    uint32_t col = 0xFFFFFFFFu;
    text_cur(name, 320.0f + nx * 320.0f * (sy / sx) * 0.75f, 240.0f - ny * 240.0f - 12.0f, scale, col, "Kopf");
}
/* ---- Teddy-Kartenauswahl: 20 Kacheln, Zeichenaufruf 0x14030ED92 -> 0x14030D4E0(i, x, y, &tex); Tabelle 0x140D92040 (0x18 je Kachel) ---- */
typedef void (*tile_t)(int i, float x, float y, void* t);
static tile_t g_orig_tile;
static float g_tile_x[20], g_tile_y[20];
static float g_tile_dx = 7.0f;   /* Namen rechts neben dem "!"-Symbol der Kachel */
/* Text in die gerade aktive 2D-Flaeche des Spiels zeichnen, ohne Leinwand oder Zeichenzustand zu aendern.
   Das Spiel sammelt 2D-Text und zeichnet ihn spaeter mit der dann aktiven Leinwand; jede eigene Umstellung
   verzerrte deshalb den Text des Teddys (riesiger Tipptext, fehlende Zaehler). x/y/scale in 640x480-Einheiten. */
static int text_cur(const char* s, float x, float y, float scale, uint32_t col, const char* where) {
    char* obj = (char*)(g_base + 0x7EE170); void* ctx = name_font();
    if (!ctx || !*(void**)obj || !readable(ctx, 0x40)) return 0;
    /* Nicht waehrend/kurz nach dem Laden eines Levels zeichnen: Absturz im Renderer (0x14049CD56) 3 s nach Levelwechsel */
    if (GetTickCount64() - g_player_since_g < 4000) return 0;
    /* Gesammelter Text wird in Bildschirmpixeln gezeichnet: Breite 640*SX, Hoehe 480*SY (0x140D837FC / 0x140D837F8).
       Unsere 640x480-Werte (4:3, mittig) daher: px = 320*SX + (x-320)*SY, py = y*SY. */
    float SX = *(float*)(g_base + 0xD837FC), SY = *(float*)(g_base + 0xD837F8);
    static int logged[2]; int li = where[0] == 'T';
    if (!logged[li]) { logged[li] = 1; logf_("Textflaeche %s: Leinwand %.1f x %.1f, Skalierung %.3f/%.3f", where, *(float*)(obj + 8), *(float*)(obj + 0xC), SX, SY); }
    if (!(SX > 0.1f && SX < 20.0f && SY > 0.1f && SY < 20.0f)) return 0;
    ((txt_t)(g_base + 0x29D5E0))(ctx, NULL, s, 320.0f * SX + (x - 320.0f) * SY, y * SY, scale * SY, 1, 1.0f, 1.0f, &col, &col);
    return 1;
}
static float g_teddy_r = 1.0f;
static void text_at(const char* s, float x, float y, float scale, uint32_t col) {
    /* Teddy: ist die aktive Flaeche die gestreckte Kachel-Flaeche (640 breit, horizontal um SX/SY gedehnt), x zurueckrechnen */
    text_cur(s, x, y, scale, col, "Teddy");
}
static void hook_tile(int i, float x, float y, void* t) {
    g_orig_tile(i, x, y, t);
    if (i < 0 || i >= 20) return;
    g_tile_x[i] = x; g_tile_y[i] = y;
    if (i != 19 || !g_teddy_names) return;
    /* Tabelle 0x140D92038 (0x18 je Kachel), +0xC = Levelnummer der Kachel. Kachel (x,y) = Mitte, 44x32,
       skaliert mit 0x140D837FC (x) / 0x140D837F8 (y); Text-Leinwand ist 640x480 mittig, daher x umrechnen. */
    float SX = *(float*)(g_base + 0xD837FC), SY = *(float*)(g_base + 0xD837F8);
    float r = (SX > 0.01f && SY > 0.01f) ? SX / SY : 1.0f;
    if (r < 0.5f || r > 4.0f) r = 1.0f;
    g_teddy_r = r;
    static int logged; if (!logged) { logged = 1; logf_("Teddy-Karte: Skalierung %.3f/%.3f", SX, SY); }
    int partner = g_remote_time && GetTickCount64() - g_remote_time < 3000;
    char pname[16]; EnterCriticalSection(&g_pose_cs); memcpy(pname, g_remote.name, 16); uint32_t plev = g_remote.level_id; LeaveCriticalSection(&g_pose_cs); pname[15] = 0;
    if (!pname[0]) strcpy(pname, g_is_host ? "Gast" : "Host");
    const char* me = g_myname[0] ? g_myname : (g_is_host ? "Host" : "Gast");
    for (int k = 0; k < 20; k++) {
        uint32_t lv = *(const uint32_t*)(g_base + 0xD92038 + k * 0x18 + 0xC);
        float tx = 320.0f + (g_tile_x[k] - 20.0f - 320.0f) * r + 9.0f + g_tile_dx;
        if (lv == g_local_level) text_at(me, tx, g_tile_y[k] - 15.0f, 0.22f, 0xFF40FF40u);
        if (partner && lv == plev) text_at(pname, tx, g_tile_y[k] + 3.0f, 0.22f, 0xFFFFC040u);
    }
}
/* ---- Diagnose Objektzustaende: SaveManager vt+0x38/+0x40/+0x50 (Abfrage), +0x58/+0x60 (Setzen).
   Objekt: +0xD0 Speichertyp, +0x38 Position. Ziel: herausfinden, welche Objekte (Schalter, Coffin Gates) ihren Zustand wie halten. */
typedef int (*sm_getobj_t)(char*, char*);
typedef int (*sm_get_t)(char*, int, float*);
typedef void (*sm_setobj_t)(char*, char*, int);
typedef void (*sm_set_t)(char*, int, float*, int);
static sm_getobj_t g_sm_getobj, g_sm_hasobj; static sm_get_t g_sm_get; static sm_setobj_t g_sm_setobj; static sm_set_t g_sm_set;
static LONG g_sm_logn;
static int sm_seen(int op, int type, const float* p) {
    static uint32_t h[1024]; static int n;
    uint32_t k = (uint32_t)op * 2654435761u ^ (uint32_t)type * 40503u ^ (uint32_t)(int)p[0] * 31u ^ (uint32_t)(int)p[1] * 131u ^ (uint32_t)(int)p[2] * 1031u;
    for (int i = 0; i < n; i++) if (h[i] == k) return 1;
    if (n < 1024) h[n++] = k; return 0;
}
static void sm_log(const char* op, int type, const float* p, int st, char* obj, void* ra) {
    if (InterlockedIncrement(&g_sm_logn) > 600) return;
    const char* cn = (obj && readable(obj, 8)) ? class_name(*(uintptr_t*)obj) : "-";
    logf_("Objektzustand %s Typ %d Pos (%.0f %.0f %.0f) Zustand %d Klasse %s Aufrufer %llx Obj %p", op, type, p[0], p[1], p[2], st, cn,
          (unsigned long long)((uintptr_t)ra - g_base + 0x140000000ull), obj);
}
static int hook_sm_getobj(char* m, char* o) {
    int r = g_sm_getobj(m, o);
    if (o && !sm_seen(1, *(int*)(o + 0xD0), (float*)(o + 0x38))) sm_log("Abfrage(Obj)", *(int*)(o + 0xD0), (float*)(o + 0x38), r, o, __builtin_return_address(0));
    return r;
}
static int hook_sm_hasobj(char* m, char* o) {
    int r = g_sm_hasobj(m, o);
    if (o && !sm_seen(2, *(int*)(o + 0xD0), (float*)(o + 0x38))) sm_log("Vorhanden(Obj)", *(int*)(o + 0xD0), (float*)(o + 0x38), r, o, __builtin_return_address(0));
    return r;
}
static int hook_sm_get(char* m, int type, float* p) {
    int r = g_sm_get(m, type, p);
    if (p && !sm_seen(3, type, p)) sm_log("Abfrage", type, p, r, NULL, __builtin_return_address(0));
    return r;
}
static void hook_sm_setobj(char* m, char* o, int st) {
    if (o && readable(o, 0x130)) {
        int k = g_setobj_n < 16 ? g_setobj_n++ : (int)(GetTickCount64() % 16);
        g_setobj[k].type = *(int*)(o + 0xD0); g_setobj[k].x = *(float*)(o + 0x38); g_setobj[k].y = *(float*)(o + 0x3C); g_setobj[k].z = *(float*)(o + 0x40);
        g_setobj[k].obj = o; g_setobj[k].t = GetTickCount64();
    }
    if (o) sm_log("Setzen(Obj)", *(int*)(o + 0xD0), (float*)(o + 0x38), st, o, __builtin_return_address(0));
    g_sm_setobj(m, o, st);
}
static void hook_sm_set(char* m, int type, float* p, int st) {
    if (p) sm_log("Setzen", type, p, st, NULL, __builtin_return_address(0));
    g_sm_set(m, type, p, st);
}
typedef void* (*fac_t)(void);
static fac_t g_fac_cal, g_fac_calobj;
static void fac_log(const char* what) {
    static LONG n; if (InterlockedIncrement(&n) > 12) return;
    void* fr[8] = {0}; USHORT k = RtlCaptureStackBackTrace(1, 8, fr, NULL);
    char b[400]; int o = snprintf(b, sizeof b, "DIAG %s erzeugt, Aufrufer:", what);
    for (int i = 0; i < k && o < 380; i++) {
        uintptr_t a = (uintptr_t)fr[i];
        if (a - g_base < 0x1100000) o += snprintf(b + o, sizeof b - o, " %llx", (unsigned long long)(a - g_base + 0x140000000ull));
        else o += snprintf(b + o, sizeof b - o, " (mod)");
    }
    logf_("%s", b);
}
static void* hook_fac_cal(void) { fac_log("Calabash-Projektil"); return g_fac_cal(); }
static void* hook_fac_calobj(void) { fac_log("Calabash-Objekt"); return g_fac_calobj(); }
static void install_obj_hooks(void) {
    {   uintptr_t v = g_base + 0x706810; int n = 0;
        if (*(uintptr_t*)(v + 0x38) == g_base + 0x33F7B0) { g_sm_get = (sm_get_t)vt_patch(v + 0x38, (void*)hook_sm_get); n++; }
        if (*(uintptr_t*)(v + 0x40) == g_base + 0x33F7A0) { g_sm_getobj = (sm_getobj_t)vt_patch(v + 0x40, (void*)hook_sm_getobj); n++; }
        if (*(uintptr_t*)(v + 0x50) == g_base + 0x33F760) { g_sm_hasobj = (sm_getobj_t)vt_patch(v + 0x50, (void*)hook_sm_hasobj); n++; }
        if (*(uintptr_t*)(v + 0x58) == g_base + 0x33F670) { g_sm_set = (sm_set_t)vt_patch(v + 0x58, (void*)hook_sm_set); n++; }
        if (*(uintptr_t*)(v + 0x60) == g_base + 0x33F580) { g_sm_setobj = (sm_setobj_t)vt_patch(v + 0x60, (void*)hook_sm_setobj); n++; }
        logf_("Objektzustand-Diagnose: %d/5 Hooks", n); }
    if (*(uintptr_t*)(g_base + 0x6B5390 + AURA_TYPE * 0x20) == g_base + 0x3CA180) { g_orig_aura = (fxthink_t)vt_patch(g_base + 0x6B5390 + AURA_TYPE * 0x20, (void*)hook_aura_think); logf_("Aura-Hook aktiv."); }
    { int n = 0; uintptr_t sites[2] = { g_base + 0x47473A, g_base + 0x4748C6 };
      for (int i = 0; i < 2; i++) { uintptr_t a = sites[i];
        if (*(uint8_t*)a == 0xE8 && a + 5 + *(int32_t*)(a + 1) == g_base + 0x474470 && patch_call_near(a, (void*)hook_viol, (void**)&g_orig_viol)) n++; }
      logf_("Violator-Hook: %d/2", n); }
    { uintptr_t a = g_base + 0x30ED92;
      if (*(uint8_t*)a == 0xE8 && a + 5 + *(int32_t*)(a + 1) == g_base + 0x30D4E0 && patch_call_near(a, (void*)hook_tile, (void**)&g_orig_tile)) logf_("Teddy-Hook aktiv."); }
    { uintptr_t a = g_base + 0x2E6E26;
      if (*(uint8_t*)a == 0xE8 && a + 5 + *(int32_t*)(a + 1) == g_base + 0x2F5700 && patch_call_near(a, (void*)hook_hudnext, (void**)&g_orig_hudnext)) logf_("Text-Hook aktiv."); }
    if (g_dlog && *(uintptr_t*)(g_base + 0xC8F490) == g_base + 0x266910) g_fac_cal = (fac_t)vt_patch(g_base + 0xC8F490, (void*)hook_fac_cal);
    if (g_dlog && *(uintptr_t*)(g_base + 0xCD5828) == g_base + 0x42D4F0) g_fac_calobj = (fac_t)vt_patch(g_base + 0xCD5828, (void*)hook_fac_calobj);
    if (*(uintptr_t*)(g_base + RVA_EXPL_VT + 0x30) == g_base + 0x42D7D0) { g_orig_expl = vt_patch(g_base + RVA_EXPL_VT + 0x30, (void*)hook_expl); g_expl_ok = 1; }
    if (*(uintptr_t*)(g_base + RVA_PUSH_VT + 0x20) == g_base + 0x444790) { g_orig_push = vt_patch(g_base + RVA_PUSH_VT + 0x20, (void*)hook_push); g_push_ok = 1; }
}
/* ---- Fallen (Klingen, Stacheln, Haemmer, Presse, Lavaplattform, Schussstatuen) ----
   Der Host ist massgeblich: er sendet Lage (+0x10..+0x28: Winkel und Position) jeder Falle, der Gast uebernimmt sie
   nach dem eigenen Tick (vtable+0x20) und aktualisiert die Lage (0x1403330F0/0x140331570). Schluessel = Startposition +0x38.
   Schussstatuen feuern ueber FireWeapon (Quelle = Griff +0x1A8): Gast unterdrueckt eigene Statuenschuesse und
   bekommt die des Hosts als echte (schaedliche) Geschosse. */
#define TRAP_N 15   /* 0..8 Fallen, 9..12 Schussstatuen, 13 SpinningBlockGenericWound (Sicheln), 14 SpinningBlock */
static const uint32_t g_trap_vt[TRAP_N] = { 0x71FDD8, 0x71FD98, 0x7233A0, 0x7231F0, 0x7216A8, 0x721998, 0x71FC20, 0x7225A0, 0x721FE0, 0x723008, 0x722F48, 0x722FC8, 0x722F88, 0x7233E0, 0x71FB70 };
static node_fn_t g_trap_orig[TRAP_N]; static int g_trap_ok;
typedef struct { char* obj; void* handle; int cls; ULONGLONG t; } trapreg_t;
#define TRAP_MAX 256
static trapreg_t g_traps[TRAP_MAX];
static void* g_traps_handle(int i) { return g_traps[i].handle; }
typedef struct { uint8_t cls, pad; int16_t kx, ky, kz; float f[7]; } trap_t;
#define TRAP_PER_PK 36
typedef struct { uint32_t magic; uint16_t version; uint16_t type; uint32_t level; uint32_t htime; uint16_t n, pad; trap_t t[TRAP_PER_PK]; } trap_pk_t;
/* G2Hammer schwingt nach der globalen Spielzeit GameFlags+4: beim Gast waehrend seines Ticks die Host-Zeit einsetzen */
static volatile uint32_t g_host_time; static volatile ULONGLONG g_host_time_rx; static volatile double g_host_rate = -1;

typedef struct { trap_t s; ULONGLONG t; } traprx_t;
static traprx_t g_traprx[128]; static volatile int g_traprx_n; static SRWLOCK g_traprx_lock = SRWLOCK_INIT;
static LONG g_trap_applied;
static int trap_is_statue(int cls) { return cls >= 9 && cls <= 12; }
static void trap_tick(char* obj, int cls) {
    ULONGLONG now = GetTickCount64();
    if (cls == 4 && !g_is_host && g_host_rate > 0 && now - g_host_time_rx < 1000) {
        uint32_t* gt = (uint32_t*)(((char* (*)(void))(g_base + RVA_GAMEFLAGS_GET))() + 4);
        uint32_t save = *gt, est = g_host_time + (uint32_t)(g_host_rate * (double)(now - g_host_time_rx));
        *gt = est; g_trap_orig[cls](obj); *gt = save;
        static LONG nl; if (InterlockedIncrement(&nl) % 3000 == 1) logf_("Hammer mit Host-Zeit %u (eigene %u, Rate %.3f/ms)", est, save, g_host_rate);
        int i, n = g_ntraps;
        for (i = 0; i < n; i++) if (g_traps[i].obj == obj) break;
        if (i == n && n < TRAP_MAX) { g_traps[n].obj = obj; g_traps[n].cls = cls; g_ntraps = n + 1; }
        if (i < TRAP_MAX) { g_traps[i].handle = *(void**)(obj + 0x1A8); g_traps[i].t = now; }
        return;
    }
    g_trap_orig[cls](obj);
    int i, n = g_ntraps;
    for (i = 0; i < n; i++) if (g_traps[i].obj == obj) break;
    if (i == n) { if (n >= TRAP_MAX) return; g_traps[n].obj = obj; g_traps[n].cls = cls; g_ntraps = n + 1; }
    g_traps[i].handle = *(void**)(obj + 0x1A8); g_traps[i].t = now;
    if (g_is_host || !g_traprx_n || now - g_traprx_time > 1000) return;
    int16_t kx = (int16_t)lrintf(*(float*)(obj + 0x38)), ky = (int16_t)lrintf(*(float*)(obj + 0x3C)), kz = (int16_t)lrintf(*(float*)(obj + 0x40));
    float f[7]; int have = 0;
    AcquireSRWLockShared(&g_traprx_lock);
    for (int k = 0; k < g_traprx_n; k++) { traprx_t* r = &g_traprx[k];
        if (r->s.cls == cls && r->s.kx == kx && r->s.ky == ky && r->s.kz == kz && now - r->t < 500) { memcpy(f, r->s.f, sizeof f); have = 1; break; } }
    ReleaseSRWLockShared(&g_traprx_lock);
    if (!have || cls == 4) return;
    {   /* weich angleichen statt springen (Host-Daten kommen nur 20x pro Sekunde): Winkel +0x14/+0x18/+0x1C mit Umlauf, Rest linear */
        float* o = (float*)(obj + 0x10); const float PI2 = 6.2831853f;
        for (int k = 0; k < 7; k++) {
            float d = f[k] - o[k];
            if (k >= 1 && k <= 3) { while (d > 3.14159265f) d -= PI2; while (d < -3.14159265f) d += PI2; }
            o[k] = (fabsf(d) > (k >= 4 ? 300.0f : 1.0f)) ? f[k] : o[k] + d * 0.25f;
        }
    }
    ((void (*)(char*))(g_base + RVA_OBJ_RELINK1))(obj);
    ((void (*)(char*))(g_base + RVA_OBJ_RELINK2))(obj);
    if (InterlockedIncrement(&g_trap_applied) % 3000 == 1) logf_("Fallen-Lage vom Host uebernommen (%ld), Klasse %d", g_trap_applied, cls);
}
#define TRAP_THUNK(n) static void trap_hook_##n(char* o) { trap_tick(o, n); }
TRAP_THUNK(0) TRAP_THUNK(1) TRAP_THUNK(2) TRAP_THUNK(3) TRAP_THUNK(4) TRAP_THUNK(5) TRAP_THUNK(6) TRAP_THUNK(7) TRAP_THUNK(8) TRAP_THUNK(9) TRAP_THUNK(10) TRAP_THUNK(11) TRAP_THUNK(12) TRAP_THUNK(13) TRAP_THUNK(14)
static void* const g_trap_hooks[TRAP_N] = { trap_hook_0, trap_hook_1, trap_hook_2, trap_hook_3, trap_hook_4, trap_hook_5, trap_hook_6, trap_hook_7, trap_hook_8, trap_hook_9, trap_hook_10, trap_hook_11, trap_hook_12, trap_hook_13, trap_hook_14 };
static void install_trap_hooks(void) {
    for (int c = 0; c < TRAP_N; c++) {
        uintptr_t vt = g_base + g_trap_vt[c];
        uintptr_t slot = vt + 0x20, f = *(uintptr_t*)slot;
        if (f < g_base + 0x1000 || f > g_base + 0x700000) continue;
        g_trap_orig[c] = vt_patch(slot, g_trap_hooks[c]); g_trap_ok++;
    }
}
static int trap_statue_src(void* src) {   /* 1 = Statue, 2 = Statue mit frischem Host-Zustand */
    if (!src) return 0;
    for (int i = 0; i < g_ntraps; i++) if (g_traps[i].handle == src && trap_is_statue(g_traps[i].cls)) {
        char* o = g_traps[i].obj; int cls = g_traps[i].cls; ULONGLONG now = GetTickCount64(); int fresh = 0;
        int16_t kx = (int16_t)lrintf(*(float*)(o + 0x38)), ky = (int16_t)lrintf(*(float*)(o + 0x3C)), kz = (int16_t)lrintf(*(float*)(o + 0x40));
        AcquireSRWLockShared(&g_traprx_lock);
        for (int k = 0; k < g_traprx_n; k++) { traprx_t* r = &g_traprx[k];
            if (r->s.cls == cls && r->s.kx == kx && r->s.ky == ky && r->s.kz == kz && now - r->t < 1000) { fresh = 1; break; } }
        ReleaseSRWLockShared(&g_traprx_lock);
        if (!fresh) {   /* Host in der Naehe der Statue: dann feuert sie dort auch */
            float px, py, pz;
            if (partner_pos(&px, &py, &pz)) {
                float dx = *(float*)(o + 0x20) - px, dz = *(float*)(o + 0x28) - pz;
                if (dx*dx + dz*dz < 6000.0f * 6000.0f) fresh = 1;
            }
        }
        return fresh ? 2 : 1;
    }
    return 0;
}
static void trap_send(void) {   /* Netz-Thread, nur Host */
    static ULONGLONG ts; ULONGLONG now = GetTickCount64();
    if (!g_is_host || !g_have_peer || now - ts < 50) return;
    ts = now;
    float px, py, pz; if (!partner_pos(&px, &py, &pz)) return;
    trap_pk_t pk; memset(&pk, 0, sizeof pk);
    pk.magic = COOP_MAGIC; pk.version = COOP_VERSION; pk.type = 1; pk.level = g_local_level;
    pk.htime = *(uint32_t*)(((char* (*)(void))(g_base + RVA_GAMEFLAGS_GET))() + 4);
    int sel[TRAP_PER_PK]; float sd[TRAP_PER_PK]; int ns = 0;
    for (int i = 0; i < g_ntraps; i++) {
        trapreg_t* r = &g_traps[i];
        if (now - r->t > 300 || !readable(r->obj, 0x60)) continue;
        float dx = *(float*)(r->obj + 0x20) - px, dz = *(float*)(r->obj + 0x28) - pz, d = dx*dx + dz*dz;
        if (d > 8000.0f * 8000.0f) continue;
        if (ns < TRAP_PER_PK) { sel[ns] = i; sd[ns++] = d; }
        else { int w = 0; for (int k = 1; k < ns; k++) if (sd[k] > sd[w]) w = k; if (d < sd[w]) { sel[w] = i; sd[w] = d; } }
    }
    for (int k = 0; k < ns; k++) {
        char* o = g_traps[sel[k]].obj; trap_t* t = &pk.t[pk.n++];
        t->cls = (uint8_t)g_traps[sel[k]].cls;
        t->kx = (int16_t)lrintf(*(float*)(o + 0x38)); t->ky = (int16_t)lrintf(*(float*)(o + 0x3C)); t->kz = (int16_t)lrintf(*(float*)(o + 0x40));
        memcpy(t->f, o + 0x10, sizeof t->f);
    }
    { static LONG c; if (InterlockedIncrement(&c) % 400 == 1) logf_("Fallen an Gast gesendet: %d (registriert %d)", pk.n, g_ntraps); }
    if (pk.n) net_send(&pk, (int)offsetof(trap_pk_t, t) + pk.n * (int)sizeof(trap_t));
}
static void trap_recv(const trap_pk_t* pk, int len);
static void trap_recv_raw(const void* pk, int len) { trap_recv((const trap_pk_t*)pk, len); }
static void trap_recv(const trap_pk_t* pk, int len) {   /* Netz-Thread, Gast */
    if (len < (int)offsetof(trap_pk_t, t) || pk->n > TRAP_PER_PK || len < (int)offsetof(trap_pk_t, t) + pk->n * (int)sizeof(trap_t) || pk->level != g_local_level) return;
    ULONGLONG now = GetTickCount64();
    AcquireSRWLockExclusive(&g_traprx_lock);
    for (int k = 0; k < pk->n; k++) {
        const trap_t* t = &pk->t[k]; int i;
        for (i = 0; i < g_traprx_n; i++) { trap_t* s = &g_traprx[i].s; if (s->cls == t->cls && s->kx == t->kx && s->ky == t->ky && s->kz == t->kz) break; }
        if (i == g_traprx_n) {
            if (g_traprx_n < 128) g_traprx_n++;
            else { int o = 0; for (int j = 1; j < 128; j++) if (g_traprx[j].t < g_traprx[o].t) o = j; i = o; }
        }
        g_traprx[i].s = *t; g_traprx[i].t = now;
    }
    g_traprx_time = now;
    ReleaseSRWLockExclusive(&g_traprx_lock);
    if (g_host_time_rx && now > g_host_time_rx) {
        double r = (double)(int32_t)(pk->htime - g_host_time) / (double)(now - g_host_time_rx);
        if (r > 0 && r < 100) g_host_rate = g_host_rate < 0 ? r : g_host_rate * 0.95 + r * 0.05;
    }
    g_host_time = pk->htime; g_host_time_rx = now;
    { static LONG c; if (InterlockedIncrement(&c) % 400 == 1) logf_("Fallen vom Host empfangen: %d (bekannt %d, hier registriert %d)", pk->n, g_traprx_n, g_ntraps); }
}
/* ---- Schalter/Tueren live nachziehen ----
   Viele Schaltobjekte haben eine Phase (+0x290, bei GenericDoor +0x2A4); Phase 0 = Start: liest den Speicherstand
   (0x14033F7B0) und springt bei vorhandenem Eintrag direkt in den Endzustand. Kommt ein Eintrag vom Partner, wird das
   passende geladene Objekt auf Phase 0 gesetzt und uebernimmt so den neuen Zustand. Nur fuer bekannte Klassen. */
typedef struct { int32_t type, state, live; float x, y, z; ULONGLONG t; } livereq_t;
static livereq_t g_live[32]; static int g_live_n;   /* nur Spiel-Thread */
static void live_request(const save_ent_t* k, int liveval) {
    if (k->lvl != level_key()) return;
    if (g_live_n >= 32) memmove(g_live, g_live + 1, 31 * sizeof *g_live), g_live_n = 31;
    livereq_t* r = &g_live[g_live_n++]; r->type = k->type; r->state = k->state; r->live = liveval; r->x = k->x; r->y = k->y; r->z = k->z; r->t = GetTickCount64();
}
static int live_phase_off(uintptr_t vt) {   /* 0 = nicht unterstuetzt */
    static uintptr_t cvt[64]; static int coff[64], n;
    for (int i = 0; i < n; i++) if (cvt[i] == vt) return coff[i];
    const char* cn = class_name(vt); int off = 0;
    static const char* ph290[] = { "kexShadowManAS2SwingHatch@@", "kexShadowManAS2SwingHatch2@@", "kexShadowManAS2Valve@@", "kexShadowManSwampLockedDoor@@",
        "kexShadowManPadlockSwamp@@", "kexShadowManFlameDoorObject@@", "kexShadowManExplodeFlameDoor@@", "kexShadowManFloridaGarageDoor@@",
        "kexShadowManGenericMoveObject@@", "kexShadowManGenericPadLockDoor@@", "kexShadowManPanel@@" };
    for (size_t i = 0; i < sizeof ph290 / sizeof *ph290; i++) if (!strcmp(cn, ph290[i])) off = 0x290;
    if (!strcmp(cn, "kexShadowManGenericDoor@@")) off = 0x2A4;
    if (n < 64) { cvt[n] = vt; coff[n] = off; n++; }
    return off;
}
static void live_check(char* obj) {
    if (!g_live_n || !obj || !readable(obj, 0x2B0)) return;
    int type = *(int*)(obj + 0xD0); float* pos = (float*)(obj + 0x38);
    ULONGLONG now = GetTickCount64();
    for (int i = 0; i < g_live_n; i++) {
        livereq_t* r = &g_live[i];
        if (now - r->t > 60000) { logf_("Live-Abgleich: kein passendes Objekt fuer Typ %d Pos (%.0f %.0f %.0f)", r->type, r->x, r->y, r->z); g_live[i--] = g_live[--g_live_n]; continue; }
        if (r->type != type || fabsf(r->x - pos[0]) > 1.0f || fabsf(r->y - pos[1]) > 1.0f || fabsf(r->z - pos[2]) > 1.0f) continue;
        uintptr_t vt = *(uintptr_t*)obj; int off = live_phase_off(vt);
        if (off) { *(int*)(obj + off) = 0; logf_("Live-Abgleich: %s Typ %d Pos (%.0f %.0f %.0f) neu initialisiert", class_name(vt), type, pos[0], pos[1], pos[2]); }
        else if (!strcmp(class_name(vt), "kexShadowManObject@@") || !strcmp(class_name(vt), "kexShadowManShootingRope@@")) {
            /* Allgemeine Objekte: Zustand liegt in +0x120 (beim Start aus dem Speicherstand). 9999 = entfernt -> wie beim Laden ausblenden. */
            int nv = r->live ? r->live - 1 : r->state;
            if (r->state == 9999) {
                *(uint32_t*)(obj + 0x290) = (*(uint32_t*)(obj + 0x290) & 0xeffeffefu) | 0x8000002u;
                *(uint32_t*)(obj + 0x294) = (*(uint32_t*)(obj + 0x294) & ~0x80u) | 0x100u;
                int old = *(int*)(obj + 0x120); if (r->live) *(int*)(obj + 0x120) = r->live - 1;
                char* an9 = *(char**)(obj + 0x240);
                if (an9 && readable(an9, 0x20)) *(int*)(an9 + 0x14) = 2;   /* Schalter: wie 0x1402EF023 (gedrueckt-Animation) */
                logf_("Live-Abgleich: %s Typ %d Pos (%.0f %.0f %.0f) ausgeblendet, +0x120 %d -> %d", class_name(vt), type, pos[0], pos[1], pos[2], old, *(int*)(obj + 0x120));
            } else {
                int old = *(int*)(obj + 0x120); *(int*)(obj + 0x120) = nv;
                char* an = *(char**)(obj + 0x240);
                if (r->state == 0 && nv == 1 && an && readable(an, 0x20)) {   /* Coffin Gate: wie 0x1402D705B ff. (Animation "oeffnen") */
                    logf_("Live-Abgleich: Coffin Gate Anim-Daten vorher %d/%d", *(int*)(an + 4), *(int*)(an + 0x14));
                    *(int*)(an + 4) = 2; *(int*)(an + 0x14) = 2;
                }
                logf_("Live-Abgleich: %s Typ %d Pos (%.0f %.0f %.0f) Zustand +0x120 %d -> %d", class_name(vt), type, pos[0], pos[1], pos[2], old, nv);
            }
        }
        else if (!strcmp(class_name(vt), "kexShadowManPlank@@")) {
            if (r->state == 1002 && *(int*)(obj + 0x290) == 0) { *(int*)(obj + 0x290) = 1; logf_("Live-Abgleich: Planke beim Partner gebrochen, faellt hier auch"); }
        }
        else logf_("Live-Abgleich: Objekt %s Typ %d Pos (%.0f %.0f %.0f) Phase %d/%d - Klasse nicht unterstuetzt", class_name(vt), type, pos[0], pos[1], pos[2], *(int*)(obj + 0x290), *(int*)(obj + 0x2A4));
        g_live[i--] = g_live[--g_live_n];
    }
}
/* ---- Planken (kexShadowManPlank, vtable 0x140722728): Tick 0x140441A20. +0x290 = 0 ruhend (Ruhelage +0x294..+0x29C),
   > 0 faellt (zaehlt hoch, nach Aufprall/300 Ticks SetState(obj, 1002)). Beim Partner losgetretene Planke: hier +0x290 = 1. ---- */
#define RVA_PLANK_VT 0x722728
typedef struct { char* o; float x, y, z; int ph; } plank_t;
static plank_t g_planks[64]; static int g_nplanks; static LONG g_planks_ep = -1;
typedef struct { float x, y, z; ULONGLONG t; } plankreq_t;
static plankreq_t g_plankreq[16]; static volatile int g_plankreq_n; static SRWLOCK g_plank_lock = SRWLOCK_INIT;
static void plank_recv(const coop_ev_t* e) {   /* Netz-Thread */
    AcquireSRWLockExclusive(&g_plank_lock);
    if (g_plankreq_n < 16) { plankreq_t* r = &g_plankreq[g_plankreq_n++]; r->x = e->sx; r->y = e->sy; r->z = e->sz; r->t = GetTickCount64(); }
    ReleaseSRWLockExclusive(&g_plank_lock);
}
static void plank_check(char* obj) {   /* Spiel-Thread, je Objektknoten */
    if (*(uintptr_t*)obj != g_base + RVA_PLANK_VT || !readable(obj, 0x2A0)) return;
    if (g_planks_ep != g_level_epoch) { g_planks_ep = g_level_epoch; g_nplanks = 0; }
    int ph = *(int*)(obj + 0x290); float* rp = (float*)(obj + 0x294);
    int i; for (i = 0; i < g_nplanks; i++) if (g_planks[i].o == obj) break;
    if (i == g_nplanks) {
        if (g_nplanks >= 64) return;
        g_planks[i].o = obj; g_planks[i].ph = ph; g_nplanks++;
        logf_("Planke erkannt: Pos (%.0f %.0f %.0f) Phase %d", rp[0], rp[1], rp[2], ph);
    }
    plank_t* pl = &g_planks[i];
    if (g_plankreq_n) {
        AcquireSRWLockExclusive(&g_plank_lock);
        ULONGLONG now = GetTickCount64();
        for (int k = 0; k < g_plankreq_n; k++) {
            plankreq_t* r = &g_plankreq[k];
            if (now - r->t > 30000) { g_plankreq[k--] = g_plankreq[--g_plankreq_n]; continue; }
            if (fabsf(r->x - rp[0]) > 5.0f || fabsf(r->y - rp[1]) > 5.0f || fabsf(r->z - rp[2]) > 5.0f) continue;
            if (*(int*)(obj + 0x290) == 0) { *(int*)(obj + 0x290) = 1; ph = 1; logf_("Planke vom Partner losgetreten, faellt hier auch: Pos (%.0f %.0f %.0f)", rp[0], rp[1], rp[2]); }
            g_plankreq[k--] = g_plankreq[--g_plankreq_n];
        }
        ReleaseSRWLockExclusive(&g_plank_lock);
        pl->ph = ph;
    }
    if (pl->ph == 0 && ph > 0 && g_have_peer) {
        coop_ev_t e = {0}; e.kind = 14; e.level = g_local_level; e.sx = rp[0]; e.sy = rp[1]; e.sz = rp[2]; ev_push_raw(&e);
        logf_("Planke losgetreten, an Partner gesendet: Pos (%.0f %.0f %.0f)", rp[0], rp[1], rp[2]);
    }
    pl->ph = ph;
}
static void hook_nodeproc(char* node) {
    if (g_dlog) {   /* Diagnose: welche Objektklassen bewegen sich in der Naehe des Spielers */
        static uintptr_t seen_vt[128]; static int nseen; static struct { char* o; float f[7]; } last[256]; static int nl;
        char* obj = *(char**)(node + 0x30); char* me = *(char* volatile*)(g_base + RVA_PLAYER_GLOBAL);
        if (obj && me && nseen < 128 && *(int*)(node + 0x24) != 0x10 && readable(obj, 0x60)) {
            float dx = *(float*)(obj + 0x20) - *(float*)(me + 0x20), dz = *(float*)(obj + 0x28) - *(float*)(me + 0x28);
            if (dx*dx + dz*dz < 3000.0f * 3000.0f) {
                int i; for (i = 0; i < nl; i++) if (last[i].o == obj) break;
                if (i == nl && nl < 256) { last[nl].o = obj; memcpy(last[nl].f, obj + 0x10, 28); nl++; }
                else if (i < nl) {
                    if (memcmp(last[i].f, obj + 0x10, 28)) {
                        uintptr_t vt = *(uintptr_t*)obj; int k; for (k = 0; k < nseen; k++) if (seen_vt[k] == vt) break;
                        if (k == nseen) { seen_vt[nseen++] = vt; logf_("DIAG bewegtes Objekt: %s vtable %p Pos (%.0f %.0f %.0f)", class_name(vt), (void*)(vt - g_base + 0x140000000ull), *(float*)(obj + 0x20), *(float*)(obj + 0x24), *(float*)(obj + 0x28)); }
                    }
                    memcpy(last[i].f, obj + 0x10, 28);
                }
            }
        }
    }
    if (g_live_n && *(int*)(node + 0x24) != 0x10) live_check(*(char**)(node + 0x30));
    if (*(int*)(node + 0x24) != 0x10) { char* po = *(char**)(node + 0x30); if (po) plank_check(po); }
    if (g_expl_ok && *(int*)(node + 0x24) != 0x10 && expl_check(node)) return;
    if (g_noderm_n > 0 && *(int*)(node + 0x24) != 0x10) {
        char* obj = *(char**)(node + 0x30);
        if (obj && readable(obj, 0x100)) {
            int type = *(int*)(obj + 0xD0); float* pos = (float*)(obj + 0x38); int hit = -1;
            AcquireSRWLockExclusive(&g_noderm_lock);
            for (int i = 0; i < g_noderm_n; i++) {
                noderm_t* r = &g_noderm[i];
                if (r->type == type && fabsf(r->x - pos[0]) < 1.0f && fabsf(r->y - pos[1]) < 1.0f && fabsf(r->z - pos[2]) < 1.0f) { hit = i; g_noderm[i] = g_noderm[--g_noderm_n]; break; }
            }
            ReleaseSRWLockExclusive(&g_noderm_lock);
            if (hit >= 0) {
                logf_("Vom Partner eingesammelt, entferne Objekt: Typ %d Pos (%.0f %.0f %.0f)", type, pos[0], pos[1], pos[2]);
                t_nodekill_remote = 1; g_orig_nodekill(node); t_nodekill_remote = 0;
                return;
            }
        }
    }
    g_nodeproc_tramp(node);
}
static int install_nodeproc_hook(void) {
    unsigned char* f = (unsigned char*)(g_base + RVA_NODEPROC);
    static const unsigned char pro[16] = { 0x48,0x8b,0xc4, 0x57, 0x48,0x83,0xec,0x60, 0x48,0xc7,0x40,0xb8,0xfe,0xff,0xff,0xff };
    if (memcmp(f, pro, 16)) return 0;
    unsigned char* tr = VirtualAlloc(NULL, 64, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    if (!tr) return 0;
    memcpy(tr, pro, 16);
    tr[16] = 0xFF; tr[17] = 0x25; *(uint32_t*)(tr + 18) = 0; *(uintptr_t*)(tr + 22) = (uintptr_t)(f + 16);
    g_nodeproc_tramp = (node_fn_t)tr;
    DWORD old; VirtualProtect(f, 16, PAGE_EXECUTE_READWRITE, &old);
    unsigned char j[16]; j[0] = 0xFF; j[1] = 0x25; *(uint32_t*)(j + 2) = 0; *(uintptr_t*)(j + 6) = (uintptr_t)hook_nodeproc; j[14] = 0x90; j[15] = 0x90;
    memcpy(f, j, 16);
    VirtualProtect(f, 16, old, &old);
    FlushInstructionCache(GetCurrentProcess(), f, 16);
    return 1;
}
/* ---- Gutschriften (Cadeaux) und Dark Souls ----
   Ressourcen-Objekt (statisch 0x140DB21E0): Werte int bei +0x1C + art*4, 0x14032D120(obj, art, menge) addiert
   (art 8 = Cadeaux), vt+0x10 liest, vt+0x40 setzt mit Aufblinken (art 3 = Schattenstufe*1000).
   Dark Souls: Verwaltung ueber 0x1402E0AA0 (+8 Anzahl, +0x18 Bitfeld "eingesammelt" je Index, +0x20 Groesse),
   Tabelle der geladenen Souls 0x140D8B970 (20 x {Griff, Index}), Zaehler je Level 0x140D8B940 + lvl*2+1.
   0x1402DFB90(mgr, griff) = Einsammeln (nur Aufruf 0x1402DC9F2); 0x1402DE490(knoten) = Soul pro Frame (Objekt +0x30,
   +0x1A8 Griff, +0x20B8 eingesammelt, +0x20B0 Ausblendzeit, +0x298 Effekt). */
#define RVA_RESOBJ 0xDB21E0
#define RVA_RESADD 0x32D120
#define RVA_DS_MGR 0x2E0AA0
#define RVA_DS_COLLECT 0x2DFB90
#define RVA_DS_CALL 0x2DC9F2
#define RVA_DS_TABLE 0xD8B970
#define RVA_DS_LVLCNT 0xD8B940
#define RVA_DS_PROC 0x2DE490
#define RVA_FX_RELEASE 0x3EAEB0
#define RVA_INV_GET 0x310A60
typedef int (*resadd_t)(char*, int, int);
static resadd_t g_resadd_tramp; static int g_resadd_ok;
typedef void (*dscol_t)(char*, char*);
static dscol_t g_orig_dscol; static node_fn_t g_dsproc_tramp; static int g_dsproc_ok;
static __thread int t_res_remote;
typedef struct { int kind, a, b, lvl; } rq_t;          /* Empfangene Gutschriften/Souls, im Spiel-Thread angewandt */
static rq_t g_rq[64]; static volatile int g_rq_n; static SRWLOCK g_rq_lock = SRWLOCK_INIT;
static char* g_dskill[20]; static volatile int g_dskill_n;   /* Griffe vom Partner eingesammelter, hier noch sichtbarer Souls */

static void* inline_hook(uintptr_t f, const unsigned char* pro, int len, void* hook) {
    if (memcmp((void*)f, pro, len)) return NULL;
    unsigned char* tr = VirtualAlloc(NULL, 64, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    if (!tr) return NULL;
    memcpy(tr, pro, len);
    tr[len] = 0xFF; tr[len + 1] = 0x25; *(uint32_t*)(tr + len + 2) = 0; *(uintptr_t*)(tr + len + 6) = f + len;
    DWORD old; VirtualProtect((void*)f, len, PAGE_EXECUTE_READWRITE, &old);
    unsigned char j[16]; j[0] = 0xFF; j[1] = 0x25; *(uint32_t*)(j + 2) = 0; *(uintptr_t*)(j + 6) = (uintptr_t)hook;
    for (int i = 14; i < len; i++) j[i] = 0x90;
    memcpy((void*)f, j, len);
    VirtualProtect((void*)f, len, old, &old);
    FlushInstructionCache(GetCurrentProcess(), (void*)f, len);
    return tr;
}
static int hook_resadd(char* obj, int kind, int amount) {
    if (g_dlog && obj == (char*)(g_base + RVA_RESOBJ) && kind != 0 && !t_res_remote) {   /* Diagnose: woher kommen Gutschriften */
        static uintptr_t seen[256]; static int ns; static LONG n;
        uintptr_t ra = (uintptr_t)__builtin_return_address(0) - g_base + 0x140000000ull, key = ra ^ ((uintptr_t)kind << 56) ^ (amount > 0 ? 1ull << 63 : 0);
        int known = 0; for (int i = 0; i < ns; i++) if (seen[i] == key) { known = 1; break; }
        if (!known && ns < 256) seen[ns++] = key;
        if ((!known || (amount > 0 && kind != 2 && kind != 4)) && InterlockedIncrement(&n) < 300)
            logf_("DIAG Ressource Art %d Menge %d von %p%s", kind, amount, (void*)ra, known ? "" : " (neu)");
    }
    if (!t_res_remote && g_have_peer && obj == (char*)(g_base + RVA_RESOBJ) && kind == 8 && amount > 0) {
        coop_ev_t e = {0}; e.kind = 3; e.level = g_local_level; e.vt = (uint32_t)kind; e.hit[0] = amount;
        ev_push_raw(&e);
        logf_("Gutschrift an Partner gesendet: Art %d Menge %d", kind, amount);
    }
    return g_resadd_tramp(obj, kind, amount);
}
static int ds_index_of(char* h) {
    char* t = (char*)(g_base + RVA_DS_TABLE);
    for (int i = 0; i < 20; i++) if (*(char**)(t + i * 16) == h) return *(int*)(t + i * 16 + 8);
    return -1;
}
static void hook_dscol(char* mgr, char* h) {
    if (!t_res_remote && g_have_peer && h) {
        int idx = ds_index_of(h);
        if (idx >= 0) {
            coop_ev_t e = {0}; e.kind = 4; e.level = g_local_level; e.hit[0] = idx;
            ev_push_raw(&e);
            logf_("Dark Soul %d eingesammelt, an Partner gesendet", idx);
        }
    }
    g_orig_dscol(mgr, h);
}
/* ---- Gegenstaende (Inventar) und Kampagnen-Flags ----
   Inventar (0x140310A60()): +0x08 30 Plaetze int32 (ungleich 0 = vorhanden, Definitionen 0x140C9AF00, 0x20 je Eintrag),
   Stapelzaehler int16 +0x80 (Id 0x14), +0x82 (Id 0x17), +0x84 (Id 1).
   Kampagnen-Flags (CF_..., Namen 0x140CA2A90): Bitfeld im SaveManager 0x140F9C680 +0x140A8, Groesse +0x140B4 Byte;
   vt+0x08 Setzen, vt+0x10 Loeschen, vt+0x18 Abfragen. Steuern Tueren, Schalter, Cutscenes, Teddy-Ziele (CF_TED_...) usw.
   Abgleich wie beim Fortschritt: Schattenkopie, Aenderungen als Ereignis (kind 9 Inventar, kind 10 Flag). */
#define INV_SLOTS 30
#define FLAG_MAXB 128
static int32_t g_inv_sh[INV_SLOTS]; static int16_t g_inv_cnt_sh[3]; static int g_inv_sh_ok;
static uint8_t g_flag_sh[FLAG_MAXB]; static int g_flag_sh_n = -1;
static uint8_t g_flag_skip[FLAG_MAXB];   /* Flags, die nicht abgeglichen werden (Hilfs-/Steuerflags) */
static int g_flag_skip_init;
static char* inv_get(void) {
    char* inv = ((char* (*)(void))(g_base + RVA_INV_GET))();
    return (inv && readable(inv, 0x90) && *(void**)inv) ? inv : NULL;
}
static char* flag_mgr(int* nbytes) {
    char* mgr = (char*)(g_base + RVA_SAVEMGR);
    if (*(uintptr_t*)mgr != g_base + 0x706810u) return NULL;
    int n = *(int*)(mgr + 0x140B4); uint8_t* bits = *(uint8_t**)(mgr + 0x140A8);
    if (n <= 0 || n > FLAG_MAXB || !bits || !readable(bits, n)) return NULL;
    *nbytes = n; return mgr;
}
static const char* flag_name(int idx) {
    const char* const* t = (const char* const*)(g_base + 0xCA2A90);
    if (idx < 0 || idx >= FLAG_MAXB * 8) return "?";
    const char* nm = t[idx];
    return (nm && (uintptr_t)nm - g_base < 0x1100000 && nm[0] == 'C' && nm[1] == 'F') ? nm : "?";
}
static void flag_skip_init(void) {
    if (g_flag_skip_init) return; g_flag_skip_init = 1;
    static const char* pre[] = { "CF_CUSTOM", "CF_OVERRIDE", "CF_CUT_", "CF_THE_HORROR", "CF_BOAT_LOOP", "CF_INTRO_SCENE", "CF_HM_" };
    for (int i = 0; i < FLAG_MAXB * 8; i++) {
        const char* nm = flag_name(i);
        for (size_t k = 0; k < sizeof pre / sizeof *pre; k++) if (!strncmp(nm, pre[k], strlen(pre[k]))) { g_flag_skip[i >> 3] |= (uint8_t)(1 << (i & 7)); break; }
    }
}
static void inv_apply(int a, int b) {   /* Spiel-Thread */
    char* inv = inv_get(); if (!inv) return;
    if (a >= 0 && a < INV_SLOTS) {
        int32_t* sl = (int32_t*)(inv + 8);
        if ((sl[a] != 0) == (b != 0)) return;
        sl[a] = b; if (g_inv_sh_ok) g_inv_sh[a] = b;
        logf_("Gegenstand vom Partner: Platz %d %s", a, b ? "erhalten" : "verbraucht");
    } else if (a >= 100 && a < 103) {
        int16_t* c = (int16_t*)(inv + 0x80) + (a - 100);
        int v = *c + b; if (v < 0) v = 0; if (v > 999) v = 999;
        *c = (int16_t)v; if (g_inv_sh_ok) g_inv_cnt_sh[a - 100] = (int16_t)v;
        logf_("Gegenstand vom Partner: Zaehler %d %+d (jetzt %d)", a - 100, b, v);
    }
}
static void flag_apply(int idx, int on) {   /* Spiel-Thread */
    int nb; char* mgr = flag_mgr(&nb); if (!mgr || idx < 0 || idx >= nb * 8) return;
    uint8_t* bits = *(uint8_t**)(mgr + 0x140A8);
    int cur = (bits[idx >> 3] >> (idx & 7)) & 1;
    if (cur == (on != 0)) return;
    void** vt = *(void***)mgr;
    ((void (*)(char*, int))vt[on ? 1 : 2])(mgr, idx);
    if (g_flag_sh_n > 0 && idx < g_flag_sh_n * 8) { if (on) g_flag_sh[idx >> 3] |= (uint8_t)(1 << (idx & 7)); else g_flag_sh[idx >> 3] &= (uint8_t)~(1 << (idx & 7)); }
    logf_("Flag vom Partner: %s (%d) %s", flag_name(idx), idx, on ? "gesetzt" : "geloescht");
    if (idx >= 0x43 && idx <= 0x46) {   /* CF_GOTTOUCHGAD/WALKGAD/SWIMGAD/POIGNE: Gad-Kraefte des Spielers neu berechnen (0x140459C00) */
        char* me = *(char* volatile*)(g_base + RVA_PLAYER_GLOBAL);
        if (me) { ((void (*)(char*))(g_base + 0x459C00))(me); logf_("Gad-Kraefte neu berechnet"); }
    }
}
/* Geheimnisse (Secrets): Bitfeld 0x140F9C1E8, bitweise ODER mit dem Partner */
#define RVA_SECRETS 0xF9C1E8
static uint32_t g_sec_sh; static int g_sec_ok;
static void sec_apply(uint32_t bits) {
    uint32_t* p = (uint32_t*)(g_base + RVA_SECRETS); uint32_t add = bits & ~*p;
    if (!add) return;
    *p |= add; g_sec_sh |= add;
    int n = 0; for (uint32_t b = add; b; b &= b - 1) n++;
    logf_("%d Geheimnis(se) vom Partner (Bits %08x, jetzt %08x)", n, add, *p);
}
static void prog_sync_tick(void) {   /* Spiel-Thread, alle 200 ms */
    char* me = *(char* volatile*)(g_base + RVA_PLAYER_GLOBAL);
    int stable = me && !in_main_menu(me) && GetTickCount64() - g_player_since_g > 3000 && g_have_peer;
    flag_skip_init();
    /* Geheimnisse */
    {
        uint32_t cur = *(uint32_t*)(g_base + RVA_SECRETS);
        if (g_sec_ok && stable && (cur & ~g_sec_sh)) {
            coop_ev_t e = {0}; e.kind = 12; e.level = g_local_level; e.vt = cur & ~g_sec_sh; ev_push_raw(&e);
            logf_("Geheimnis gefunden, an Partner gesendet (Bits %08x)", cur & ~g_sec_sh);
        }
        g_sec_sh = cur; g_sec_ok = me && !in_main_menu(me);
    }
    /* Inventar */
    char* inv = inv_get();
    if (inv) {
        int32_t* sl = (int32_t*)(inv + 8); int16_t* cn = (int16_t*)(inv + 0x80);
        int changes = 0;
        if (g_inv_sh_ok) { for (int i = 0; i < INV_SLOTS; i++) if ((sl[i] != 0) != (g_inv_sh[i] != 0)) changes++; for (int i = 0; i < 3; i++) if (cn[i] != g_inv_cnt_sh[i]) changes++; }
        if (g_inv_sh_ok && stable && changes > 0 && changes <= 3) {
            for (int i = 0; i < INV_SLOTS; i++) if ((sl[i] != 0) != (g_inv_sh[i] != 0)) {
                coop_ev_t e = {0}; e.kind = 9; e.level = g_local_level; e.vt = (uint32_t)i; e.hit[0] = sl[i]; ev_push_raw(&e);
                logf_("Gegenstand an Partner gesendet: Platz %d %s", i, sl[i] ? "erhalten" : "verbraucht");
            }
            for (int i = 0; i < 3; i++) if (cn[i] != g_inv_cnt_sh[i]) {
                coop_ev_t e = {0}; e.kind = 9; e.level = g_local_level; e.vt = (uint32_t)(100 + i); e.hit[0] = cn[i] - g_inv_cnt_sh[i]; ev_push_raw(&e);
                logf_("Gegenstand an Partner gesendet: Zaehler %d %+d", i, cn[i] - g_inv_cnt_sh[i]);
            }
        }
        memcpy(g_inv_sh, sl, sizeof g_inv_sh); memcpy(g_inv_cnt_sh, cn, sizeof g_inv_cnt_sh); g_inv_sh_ok = 1;
    }
    /* Kampagnen-Flags */
    int nb; char* mgr = flag_mgr(&nb);
    if (mgr) {
        uint8_t* bits = *(uint8_t**)(mgr + 0x140A8);
        int changes = 0;
        if (g_flag_sh_n == nb) for (int i = 0; i < nb; i++) changes += __builtin_popcount((bits[i] ^ g_flag_sh[i]) & ~g_flag_skip[i]);
        if (g_flag_sh_n == nb && stable && changes > 0 && changes <= 8) {
            for (int i = 0; i < nb * 8; i++) {
                int b = (bits[i >> 3] >> (i & 7)) & 1, o = (g_flag_sh[i >> 3] >> (i & 7)) & 1;
                if (b == o || ((g_flag_skip[i >> 3] >> (i & 7)) & 1)) continue;
                coop_ev_t e = {0}; e.kind = 10; e.level = g_local_level; e.vt = (uint32_t)i; e.hit[0] = b; ev_push_raw(&e);
                logf_("Flag an Partner gesendet: %s (%d) %s", flag_name(i), i, b ? "gesetzt" : "geloescht");
            }
        } else if (changes > 8 && g_flag_sh_n == nb) logf_("Flags neu eingelesen (%d Aenderungen, Laden/Levelwechsel), nichts gesendet.", changes);
        memcpy(g_flag_sh, bits, nb); g_flag_sh_n = nb;
    }
}
static void rq_recv(const coop_ev_t* e) {   /* Netz-Thread */
    AcquireSRWLockExclusive(&g_rq_lock);
    if (g_rq_n < 64) { rq_t* r = &g_rq[g_rq_n++]; r->kind = (int)e->kind; r->a = (int)e->vt; r->b = e->hit[0]; r->lvl = (int)e->level; }
    ReleaseSRWLockExclusive(&g_rq_lock);
}
static struct { int idx; ULONGLONG t; } g_dspend[8]; static int g_dspend_n;
static char* ds_take(int idx) {   /* Griff der sichtbaren Soul idx aus der Tabelle nehmen */
    char* t = (char*)(g_base + RVA_DS_TABLE); char* h = NULL;
    for (int i = 0; i < 20; i++) if (*(int*)(t + i * 16 + 8) == idx) {
        h = *(char**)(t + i * 16);
        *(int*)(t + i * 16 + 8) = -1;
        if (h) { *(char**)(t + i * 16) = NULL; LONG o = InterlockedExchangeAdd((LONG*)(h + 0x48), -1); if (o < 1) InterlockedExchange((LONG*)(h + 0x48), 0); }
        break;
    }
    return h;
}
static void ds_pend_tick(void) {
    ULONGLONG now = GetTickCount64();
    for (int i = 0; i < g_dspend_n; ) {
        char* h = ds_take(g_dspend[i].idx);
        if (h && g_dskill_n < 20) { g_dskill[g_dskill_n++] = h; logf_("Dark Soul %d vom Partner: jetzt hier aufgetaucht, wird ausgeblendet", g_dspend[i].idx); }
        if (h || now - g_dspend[i].t > 20000) { g_dspend[i] = g_dspend[--g_dspend_n]; continue; }
        i++;
    }
}
static void ds_apply(int idx, int lvl) {   /* Spiel-Thread: Soul idx gilt als eingesammelt (ohne Einsammel-Animation) */
    char* mgr = ((char* (*)(void))(g_base + RVA_DS_MGR))();
    if (!mgr || idx < 0 || (uint64_t)idx >= *(uint64_t*)(mgr + 0x20)) { logf_("Dark Soul %d vom Partner: ungueltig", idx); return; }
    unsigned char* bits = *(unsigned char**)(mgr + 0x18);
    if (bits[idx]) { logf_("Dark Soul %d vom Partner: hier schon eingesammelt", idx); return; }
    char* h = ds_take(idx);
    if (!h && g_dspend_n < 8) { g_dspend[g_dspend_n].idx = idx; g_dspend[g_dspend_n].t = GetTickCount64(); g_dspend_n++; }   /* Soul existiert hier evtl. noch nicht (z. B. Govi gerade erst zerstoert) */
    bits[idx] = 1;
    if (lvl >= 0 && lvl < 38) { int li = lvl >= 0x13 ? lvl - 0x13 : lvl; ((unsigned char*)(g_base + RVA_DS_LVLCNT))[li * 2 + 1]++; }
    int n = ++*(int*)(mgr + 8);
    static const int thr[10] = { 1, 3, 7, 15, 23, 35, 51, 71, 95, 120 };
    int L = 0; for (int i = 0; i < 10; i++) if (n >= thr[i]) L = i + 1;
    char* ro = (char*)(g_base + RVA_RESOBJ); void** vt = *(void***)ro;
    int cur = ((int (*)(char*, int))vt[2])(ro, 3);
    if (L * 1000 > cur) ((void (*)(char*, int, int))vt[8])(ro, 3, L * 1000);
    if (h && g_dskill_n < 20) g_dskill[g_dskill_n++] = h;
    logf_("Dark Soul %d vom Partner gutgeschrieben (jetzt %d, Stufe %d)%s", idx, n, L, h ? ", wird hier ausgeblendet" : "");
}
static void rq_tick(void) {   /* Spiel-Thread */
    if (g_dspend_n) ds_pend_tick();
    if (!g_rq_n) return;
    rq_t q[64]; int n;
    AcquireSRWLockExclusive(&g_rq_lock); n = g_rq_n; memcpy(q, g_rq, n * sizeof *q); g_rq_n = 0; ReleaseSRWLockExclusive(&g_rq_lock);
    for (int i = 0; i < n; i++) {
        if (q[i].kind == 3 && g_resadd_tramp) {
            t_res_remote = 1; g_resadd_tramp((char*)(g_base + RVA_RESOBJ), q[i].a, q[i].b); t_res_remote = 0;
            int inv_ok = 0;
            if (q[i].a == 8) {   /* Inventar/Pausemenue: wie im Cadeaux-Rueckruf 0x1403397D0 -> Inventar vt+0xE8 (Zaehler je Level, Summe, Neuzaehlung) */
                char* inv = ((char* (*)(void))(g_base + RVA_INV_GET))();
                if (inv && *(void**)inv) { void** vt = *(void***)inv; for (int k = 0; k < q[i].b && k < 100; k++) ((void (*)(char*))vt[0xE8 / 8])(inv); inv_ok = 1; }
            }
            logf_("Gutschrift vom Partner: Art %d Menge %d%s", q[i].a, q[i].b, inv_ok ? " (+Inventar)" : "");
        } else if (q[i].kind == 4) ds_apply(q[i].b, q[i].lvl);
        else if (q[i].kind == 9) inv_apply(q[i].a, q[i].b);
        else if (q[i].kind == 10) flag_apply(q[i].a, q[i].b);
        else if (q[i].kind == 12) sec_apply((uint32_t)q[i].a);
        else if (q[i].kind == 13) hp_set(q[i].a, 0);
    }
}
static void hook_dsproc(char* node) {
    if (g_dskill_n > 0) {
        char* obj = *(char**)(node + 0x30);
        if (obj && readable(obj, 0x20C0)) {
            char* h = *(char**)(obj + 0x1A8);
            for (int i = 0; i < g_dskill_n; i++) if (g_dskill[i] == h) {
                g_dskill[i] = g_dskill[--g_dskill_n];
                if (!*(unsigned char*)(obj + 0x20B8) && *(int*)(node + 0x24) != 0x10 && g_orig_nodekill) {
                    /* Nicht den Einsammel-Ablauf (+0x20B8) nutzen: dabei fliegt die Soul zum lokalen Spieler. Knoten direkt entfernen. */
                    char* fx = *(char**)(obj + 0x298);
                    if (fx) { ((void (*)(char*))(g_base + RVA_FX_RELEASE))(fx); *(char**)(obj + 0x298) = NULL; }
                    logf_("Dark Soul vom Partner eingesammelt, entferne sie hier");
                    t_nodekill_remote = 1; g_orig_nodekill(node); t_nodekill_remote = 0;
                    return;
                }
                break;
            }
        }
    }
    g_dsproc_tramp(node);
}
/* ---- Ereignis-Sync (Schalter, Coffin Gates, Tueren ...) ----
   Das Spiel steuert Schalter/Tore ueber Ereignis-Kontexte (Skript-Events). Zustand ctx+0xA0, Kennung ctx+0x8C/+0x90/+0x88,
   ctx+0xC Bit 4 = wird im Spielstand gemerkt (Tabelle SaveManager+0xC098). SetEventState = 0x1402F3AC0.
   Alle Kontexte haengen in zwei Listen: Welt(0x140F5ED78)+0x1D0/+0x1D8 -> +8 Liste (Knoten +8 naechster, +0x30 Objekt). */
#define RVA_SETEV 0x2F3AC0
#define RVA_WORLD 0xF5ED78
#define RVA_EVTYPE_ID 0xC93518
#define RVA_SAVEMGR_GET 0x347560
typedef void (*setev_t)(char*, int);
static setev_t g_setev_tramp; static __thread int t_ev_remote;
static coop_ev_t g_evq[64]; static volatile int g_evq_n; static SRWLOCK g_evq_lock = SRWLOCK_INIT;
static int ev_is_ctx(char* o) {
    if (!readable(o, 0xA8)) return 0;
    void** vt = *(void***)o;
    if (!readable(vt, 8) || !vt[0]) return 0;
    char* t = ((char* (*)(char*))vt[0])(o);
    int id = *(int*)(g_base + RVA_EVTYPE_ID);
    for (int i = 0; t && i < 16; i++) { if (!readable(t, 0x28)) return 0; if (*(int*)(t + 8) == id) return 1; t = *(char**)(t + 0x20); }
    return 0;
}
static char* ev_find(int a, int b, int c, int* walked) {
    char* w = *(char**)(g_base + RVA_WORLD); *walked = 0;
    if (!w || !readable(w + 0x1D0, 16)) return NULL;
    for (int li = 0; li < 2; li++) {
        char* m = *(char**)(w + 0x1D0 + li * 8);
        if (!m || !readable(m, 0x10)) continue;
        char* n = *(char**)(m + 8);
        for (int g = 0; n && g < 20000; g++) {
            if (!readable(n, 0x38)) break;
            char* o = *(char**)(n + 0x30);
            if (o && ev_is_ctx(o)) {
                (*walked)++;
                if (*(int*)(o + 0x8C) == a && *(int*)(o + 0x90) == b && *(int*)(o + 0x88) == c) return o;
            }
            n = *(char**)(n + 8);
        }
    }
    return NULL;
}
static const char* ev_objname(char* ctx) {
    char* nd = *(char**)(ctx + 0x10);
    if (!nd || !readable(nd, 0x38)) return "-";
    char* o = *(char**)(nd + 0x30);
    if (!o || !readable(o, 8)) return "-";
    return class_name(*(uintptr_t*)o);
}
typedef struct { char* ctx; int ids[3]; int pers, st; ULONGLONG t; } evpend_t;
static evpend_t g_evpend[32]; static int g_evpend_n;
static void ev_send(const int* ids, int st, int old, int fl) {
    coop_ev_t e = {0}; e.kind = 11; e.level = g_local_level; e.vt = (uint32_t)st;
    memcpy(e.hit, ids, 12); memcpy(&e.sx, &old, 4); memcpy(&e.sy, &fl, 4);
    ev_push_raw(&e);
}
static void hook_setev(char* ctx, int st) {
    int old = *(int*)(ctx + 0xA0);
    uintptr_t ra = (uintptr_t)__builtin_return_address(0) - g_base + 0x140000000ull;
    g_setev_tramp(ctx, st);
    if (old == st || t_ev_remote) return;
    int ids[3] = { *(int*)(ctx + 0x8C), *(int*)(ctx + 0x90), *(int*)(ctx + 0x88) };
    int pers = (*(int*)(ctx + 0xC) >> 4) & 1;
    int load = ra == 0x1402F2B11ull || ra == 0x1402F2D1Aull;   /* Wiederherstellen beim Laden des Levels */
    char* me = *(char* volatile*)(g_base + RVA_PLAYER_GLOBAL);
    int stable = me && !in_main_menu(me) && GetTickCount64() - g_player_since_g > 2000;
    /* Wie die andere Mod: nur das Ausloesen (0 -> x durch einen Trigger, Aufrufer 0x1402F12F4) wird beim Partner nachgespielt,
       den Rest erledigt dort die eigene Spiellogik. Das Ausloesen wird kurz zurueckgehalten, bis klar ist, welche Logik es abarbeitet:
       Kamerafahrt (0x1402EF450..) -> nicht senden; Coffin Gate mit Spieler-Ausrichtung (0x1402D6BE4) -> beim Partner direkt Zustand 5 (Tor auf).
       Gespeicherte Ereignisse schicken zusaetzlich ihren Endzustand (nur fuer den Spielstand). */
    int act = old == 0 && st != 0 && ra == 0x1402F12F4ull;
    int ok = !load && stable && g_have_peer;
    static LONG n;
    if (InterlockedIncrement(&n) < 500)
        logf_("Ereignis %d/%d/%d: %d -> %d, Objekt %s, Aufrufer %llx%s%s", ids[0], ids[1], ids[2], old, st, ev_objname(ctx),
              (unsigned long long)ra, pers ? ", gespeichert" : "", load ? " (Laden)" : "");
    if (!ok) return;
    if (act) {
        if (g_evpend_n < 32) { evpend_t* p = &g_evpend[g_evpend_n++]; p->ctx = ctx; memcpy(p->ids, ids, 12); p->pers = pers; p->st = st; p->t = GetTickCount64(); }
        else ev_send(ids, st, 0, pers | 2);
        return;
    }
    for (int i = 0; i < g_evpend_n; i++) if (g_evpend[i].ctx == ctx && !memcmp(g_evpend[i].ids, ids, 12)) {
        g_evpend[i] = g_evpend[--g_evpend_n];
        if (ra >= 0x1402EF450ull && ra < 0x1402EF700ull) logf_("Ereignis %d/%d/%d ist eine Kamerafahrt, nicht an Partner gesendet", ids[0], ids[1], ids[2]);
        else if (ra == 0x1402D6BE4ull) { ev_send(ids, st, 1, pers | 4); logf_("Ereignis %d/%d/%d (Coffin Gate) an Partner: direkt Zustand %d", ids[0], ids[1], ids[2], st); }
        else { ev_send(ids, 1, 0, pers | 2); logf_("Ereignis %d/%d/%d ausgeloest, an Partner gesendet", ids[0], ids[1], ids[2]); }
        break;
    }
    if (pers) ev_send(ids, st, old, pers);
}
static void evpend_flush(void) {   /* Spiel-Thread: zurueckgehaltene Ausloeser ohne Folgeschritt nach 0,5 s senden */
    ULONGLONG now = GetTickCount64();
    for (int i = 0; i < g_evpend_n; ) {
        if (now - g_evpend[i].t > 500) {
            ev_send(g_evpend[i].ids, 1, 0, g_evpend[i].pers | 2);
            logf_("Ereignis %d/%d/%d ausgeloest, an Partner gesendet", g_evpend[i].ids[0], g_evpend[i].ids[1], g_evpend[i].ids[2]);
            g_evpend[i] = g_evpend[--g_evpend_n]; continue;
        }
        i++;
    }
}
static void evq_recv(const coop_ev_t* e) {   /* Netz-Thread */
    AcquireSRWLockExclusive(&g_evq_lock);
    if (g_evq_n < 64) g_evq[g_evq_n++] = *e;
    ReleaseSRWLockExclusive(&g_evq_lock);
}
static void evq_tick(void) {   /* Spiel-Thread */
    if (g_evpend_n) evpend_flush();
    if (!g_evq_n || !g_setev_tramp) return;
    char* me = *(char* volatile*)(g_base + RVA_PLAYER_GLOBAL);
    if (!me || in_main_menu(me) || GetTickCount64() - g_player_since_g < 1500) return;   /* erst wenn das Level steht */
    coop_ev_t q[64]; int n;
    AcquireSRWLockExclusive(&g_evq_lock); n = g_evq_n; memcpy(q, g_evq, n * sizeof *q); g_evq_n = 0; ReleaseSRWLockExclusive(&g_evq_lock);
    for (int i = 0; i < n; i++) {
        int st = (int)q[i].vt, old, fl, walked; memcpy(&old, &q[i].sx, 4); memcpy(&fl, &q[i].sy, 4);
        int pers = fl & 1, act = (fl >> 1) & 1, direct = (fl >> 2) & 1;
        char* ctx = ev_find(q[i].hit[0], q[i].hit[1], q[i].hit[2], &walked);
        if (ctx) {
            int cur = *(int*)(ctx + 0xA0);
            if (direct) {
                if (cur != 0 && cur != 1) { logf_("Coffin Gate %d/%d/%d vom Partner: hier schon %d", q[i].hit[0], q[i].hit[1], q[i].hit[2], cur); continue; }
                t_ev_remote = 1; g_setev_tramp(ctx, st); t_ev_remote = 0;
                logf_("Coffin Gate %d/%d/%d vom Partner: direkt auf %d gesetzt (ohne Kamera/Ausrichtung)", q[i].hit[0], q[i].hit[1], q[i].hit[2], st);
                continue;
            }
            if (!act) continue;   /* Endzustand nur fuer den Spielstand; hier laeuft die eigene Logik */
            if (cur != 0) { logf_("Ereignis %d/%d/%d vom Partner ausgeloest: hier schon aktiv (%d)", q[i].hit[0], q[i].hit[1], q[i].hit[2], cur); continue; }
            t_ev_remote = 1; g_setev_tramp(ctx, 1); t_ev_remote = 0;
            logf_("Ereignis %d/%d/%d vom Partner ausgeloest, hier gestartet, Objekt %s", q[i].hit[0], q[i].hit[1], q[i].hit[2], ev_objname(ctx));
        } else if (pers && !act && !direct) {
            char* mgr = ((char* (*)(void))(g_base + RVA_SAVEMGR_GET))();
            if (mgr && *(void**)mgr) {
                char fake[0xB0]; memset(fake, 0, sizeof fake);
                *(int*)(fake + 0x8C) = q[i].hit[0]; *(int*)(fake + 0x90) = q[i].hit[1]; *(int*)(fake + 0x88) = q[i].hit[2];
                ((void (*)(char*, char*, int))(*(void***)mgr)[0x188 / 8])(mgr, fake, st);
                logf_("Ereignis %d/%d/%d vom Partner (-> %d): nicht in diesem Level (%d durchsucht), im Spielstand vermerkt", q[i].hit[0], q[i].hit[1], q[i].hit[2], st, walked);
            }
        }
    }
}
static void install_ev_hook(void) {
    static const unsigned char p[15] = { 0x48,0x89,0x5C,0x24,0x08, 0x57, 0x48,0x83,0xEC,0x20, 0x8B,0xFA, 0x48,0x8B,0xD9 };
    g_setev_tramp = (setev_t)inline_hook(g_base + RVA_SETEV, p, 15, (void*)hook_setev);
    logf_("Ereignis-Sync %s", g_setev_tramp ? "aktiv" : "NICHT aktiv (Code passt nicht)");
}
static void install_res_hooks(void) {
    static const unsigned char pa[15] = { 0x48,0x89,0x5c,0x24,0x08, 0x48,0x89,0x74,0x24,0x10, 0x57, 0x48,0x83,0xec,0x20 };
    g_resadd_tramp = (resadd_t)inline_hook(g_base + RVA_RESADD, pa, 15, (void*)hook_resadd); g_resadd_ok = g_resadd_tramp != NULL;
    static const unsigned char pd[16] = { 0x40,0x55, 0x53, 0x57, 0x48,0x8d,0x6c,0x24,0xe0, 0x48,0x81,0xec,0x20,0x01,0x00,0x00 };
    g_dsproc_tramp = (node_fn_t)inline_hook(g_base + RVA_DS_PROC, pd, 16, (void*)hook_dsproc); g_dsproc_ok = g_dsproc_tramp != NULL;
    uintptr_t a = g_base + RVA_DS_CALL;
    if (*(uint8_t*)a == 0xE8 && a + 5 + *(int32_t*)(a + 1) == g_base + RVA_DS_COLLECT)
        patch_call_near(a, (void*)hook_dscol, (void**)&g_orig_dscol);
}
/* ---- Lebensenergie-Kugeln ----
   Eigenes Objektsystem (kein Knoten): Aktualisierung je Art ueber die Funktionstabelle 0x1406B5598,
   Eintrag 0x1406B55F0 = 0x1403D5CE0(obj). Objekt: +8/+0xC/+0x10 Position, +0x60 eingesammelt (Byte),
   +0x44/+0x48 Ausblenden (80.0), +0x68 Art, +0x8C Menge. Beim Einsammeln: Ton, 0x140339380(menge) heilt, +0x60++. */
#define RVA_ORB_SLOT 0x6B55F0
#define RVA_ORB_UPD 0x3D5CE0
typedef void (*orb_fn_t)(char*);
static orb_fn_t g_orig_orb; static int g_orb_ok;
typedef struct { int type; float x, y, z; ULONGLONG t; } orbrm_t;
static orbrm_t g_orbrm[32]; static volatile int g_orbrm_n; static SRWLOCK g_orbrm_lock = SRWLOCK_INIT;
static void orb_ev_recv(const coop_ev_t* e) {   /* Netz-Thread */
    AcquireSRWLockExclusive(&g_orbrm_lock);
    ULONGLONG now = GetTickCount64(); int w = 0;
    for (int i = 0; i < g_orbrm_n; i++) if (now - g_orbrm[i].t < 30000) g_orbrm[w++] = g_orbrm[i];
    if (w < 32) { orbrm_t* r = &g_orbrm[w++]; r->type = (int)e->vt; r->x = e->sx; r->y = e->sy; r->z = e->sz; r->t = now; }
    g_orbrm_n = w;
    ReleaseSRWLockExclusive(&g_orbrm_lock);
}
static void orb_common(char* o, orb_fn_t orig, int kind2);
static orb_fn_t g_orig_orb2; static int g_orb2_ok;
static void hook_orb2(char* o) { orb_common(o, g_orig_orb2, 1); }
static void hook_orb(char* o) { orb_common(o, g_orig_orb, 0); }
static void orb_common(char* o, orb_fn_t orig, int kind2) {
    unsigned char before = *(unsigned char*)(o + 0x60);
    if (!before && g_orbrm_n > 0) {
        int type = *(int*)(o + 0x68); float x = *(float*)(o + 8), y = *(float*)(o + 0xC), z = *(float*)(o + 0x10); int hit = 0;
        AcquireSRWLockExclusive(&g_orbrm_lock);
        for (int i = 0; i < g_orbrm_n; i++) {
            orbrm_t* r = &g_orbrm[i];
            if (r->type == type && fabsf(r->x - x) < 40.0f && fabsf(r->z - z) < 40.0f && fabsf(r->y - y) < 400.0f) { g_orbrm[i] = g_orbrm[--g_orbrm_n]; hit = 1; break; }
        }
        ReleaseSRWLockExclusive(&g_orbrm_lock);
        if (hit) {
            *(unsigned char*)(o + 0x60) = 1; if (!kind2) { *(float*)(o + 0x44) = 80.0f; *(float*)(o + 0x48) = 80.0f; }
            logf_(kind2 ? "Voodoo vom Partner eingesammelt, blende hier aus: Art %d Pos (%.0f %.0f %.0f)" : "Lebensenergie vom Partner eingesammelt, blende hier aus: Art %d Pos (%.0f %.0f %.0f)", type, x, y, z);
            orig(o); return;
        }
    }
    orig(o);
    if (!before && *(unsigned char*)(o + 0x60) && g_have_peer) {
        coop_ev_t e = {0}; e.kind = 5; e.level = g_local_level; e.vt = (uint32_t)*(int*)(o + 0x68);
        e.sx = *(float*)(o + 8); e.sy = *(float*)(o + 0xC); e.sz = *(float*)(o + 0x10);
        ev_push_raw(&e);
        logf_(kind2 ? "Voodoo eingesammelt, an Partner gesendet: Art %d Pos (%.0f %.0f %.0f)" : "Lebensenergie eingesammelt, an Partner gesendet: Art %d Pos (%.0f %.0f %.0f)", e.vt, e.sx, e.sy, e.sz);
    }
}
static void install_orb_hook(void) {
    uintptr_t* slot = (uintptr_t*)(g_base + RVA_ORB_SLOT);
    if (*slot != g_base + RVA_ORB_UPD) return;
    g_orig_orb = (orb_fn_t)*slot;
    DWORD old; VirtualProtect(slot, 8, PAGE_READWRITE, &old);
    *slot = (uintptr_t)hook_orb;
    VirtualProtect(slot, 8, old, &old);
    g_orb_ok = 1;
    uintptr_t* s2 = (uintptr_t*)(g_base + 0x6B5750);   /* Voodoo-Powerup: 0x1403E2750 (gleicher Aufbau, +0x60 eingesammelt) */
    if (*s2 == g_base + 0x3E2750) {
        g_orig_orb2 = (orb_fn_t)*s2;
        VirtualProtect(s2, 8, PAGE_READWRITE, &old); *s2 = (uintptr_t)hook_orb2; VirtualProtect(s2, 8, old, &old);
        g_orb2_ok = 1;
    }
}
/* ---- Geschosse des Partners sichtbar, aber harmlos ----
   FireWeapon(quelle, ziel, waffe, pos*, richtung*, a6, ohneRueckstoss, ohneMunition) -> Geschoss (+8 Pos, +0x20 Geschw.,
   +0x70 Quelle, +0x78 Ziel, +0x80 Waffenbeschreibung). Treffer laufen ueber 0x14035CEB0(ziel, geschoss) (Inline-Hook):
   fuer Geister-Geschosse wird der Treffer verworfen. Gesendet werden Schuesse des eigenen Mike und eigener Gegner. */
#define RVA_PHIT 0x35CEB0
typedef void (*phit_t)(char*, char*);
static phit_t g_phit_tramp; static int g_phit_ok;
/* g_ghost_w weiter oben deklariert */
static coop_ev_t g_gq[32]; static volatile int g_gq_n; static SRWLOCK g_gq_lock = SRWLOCK_INIT;
static LONG g_ghost_sent, g_ghost_made, g_ghost_hits;
static int ghost_has(char* p) { for (int i = 0; i < 64; i++) if (g_gproj[i] == p) return i; return -1; }
static void hook_phit(char* target, char* proj) {
    if (proj && ghost_has(proj) >= 0 && *(void**)(proj + 0x70) == NULL) {
        if (InterlockedIncrement(&g_ghost_hits) % 20 == 1) logf_("Geister-Geschoss trifft, Schaden verworfen (%ld)", g_ghost_hits);
        return;
    }
    g_phit_tramp(target, proj);
}
static void ghost_fire_sent(void* src, int weapon, const float* pos, const float* dir, int a6) {
    char* me = *(char* volatile*)(g_base + RVA_PLAYER_GLOBAL);
    int send = 0;
    if (me && src == *(void**)(me + 0x1A8)) send = 1;
    else for (int i = 0; i < g_nactors; i++) { actor_t* t = &g_actors[i]; if (t->own && *(void**)(t->obj + 0x1A8) == src) { send = 1; break; } }
    if (!send || !pos || !dir) return;
    coop_ev_t e = {0}; e.kind = 6; e.level = g_local_level; e.vt = (uint32_t)weapon;
    if (weapon == 1) {   /* Schattenwaffe: Ladezeit (ms, 0x140DB220C) bestimmt Groesse und Reichweite des Geschosses */
        int ms = *(int*)(g_base + 0xDB220C); if (ms < 0) ms = 0; if (ms > 65535) ms = 65535;
        e.vt |= (uint32_t)ms << 16;
    }
    e.sx = pos[0]; e.sy = pos[1]; e.sz = pos[2]; memcpy(e.hit, dir, 12); memcpy(&e.amount, &a6, 4);
    ev_push_raw(&e);
    if (InterlockedIncrement(&g_ghost_sent) % 20 == 1) logf_("Schuss an Partner gesendet (%ld): Waffe %d", g_ghost_sent, weapon);
}
static void gq_recv(const coop_ev_t* e) {   /* Netz-Thread */
    AcquireSRWLockExclusive(&g_gq_lock);
    if (g_gq_n < 32) g_gq[g_gq_n++] = *e;
    ReleaseSRWLockExclusive(&g_gq_lock);
}
static void gq_tick(void) {   /* Spiel-Thread */
    if (!g_gq_n || !g_orig_fire || !g_phit_ok) { g_gq_n = 0; return; }
    coop_ev_t q[32]; int n;
    AcquireSRWLockExclusive(&g_gq_lock); n = g_gq_n; memcpy(q, g_gq, n * sizeof *q); g_gq_n = 0; ReleaseSRWLockExclusive(&g_gq_lock);
    for (int i = 0; i < n; i++) {
        int harmful = (q[i].vt & 0x100u) != 0; uint32_t wpn = q[i].vt & 0xFFu;
        if (q[i].level != g_local_level || wpn >= 63) continue;
        float pos[4] = { q[i].sx, q[i].sy, q[i].sz, 0 }, dir[4] = { 0 }; int a6; memcpy(dir, q[i].hit, 12); memcpy(&a6, &q[i].amount, 4);
        int* hold = (int*)(g_base + 0xDB220C); int hold_old = *hold;
        if (wpn == 1) *hold = (int)(q[i].vt >> 16);   /* Ladezeit des Partners fuer das Geschoss */
        t_ghost_fire = 1;
        char* p = (char*)g_orig_fire(NULL, NULL, (void*)(intptr_t)wpn, pos, dir, (void*)(intptr_t)a6, (void*)1, (void*)1);
        t_ghost_fire = 0;
        if (wpn == 1) { *hold = hold_old; static LONG nl; if (InterlockedIncrement(&nl) < 10) logf_("Schattenschuss des Partners mit Ladezeit %u ms", q[i].vt >> 16); }
        { static uint64_t seenw; if (!(seenw >> wpn & 1)) { seenw |= 1ull << wpn; logf_("DIAG Geister-Schuss Waffe %u: Geschoss %p (%s), a6 %d", wpn, p, p ? class_name(*(uintptr_t*)p) : "-", a6); } }
        if (harmful) { int w = g_hshot_w++ & 15; g_hshot[w].x = pos[0]; g_hshot[w].y = pos[1]; g_hshot[w].z = pos[2]; g_hshot[w].t = GetTickCount64(); }
        if (p && harmful) { static LONG nh; if (InterlockedIncrement(&nh) % 20 == 1) logf_("Statuenschuss vom Host erzeugt (%ld): Waffe %u", nh, wpn); continue; }
        if (p) {
            int w = g_ghost_w; g_gproj[w & 63] = p; g_ghost_w = w + 1;
            if (InterlockedIncrement(&g_ghost_made) % 20 == 1) logf_("Geister-Geschoss erzeugt (%ld): Waffe %d", g_ghost_made, q[i].vt);
        }
    }
}
static void install_phit_hook(void) {
    static const unsigned char pp[15] = { 0x4c,0x8b,0xdc, 0x49,0x89,0x5b,0x08, 0x57, 0x48,0x81,0xec,0x90,0x00,0x00,0x00 };
    g_phit_tramp = (phit_t)inline_hook(g_base + RVA_PHIT, pp, 15, (void*)hook_phit); g_phit_ok = g_phit_tramp != NULL;
}
static void game_tick_inner(void) {
    ULONGLONG now = GetTickCount64();
    if (now - g_last_tick < 10) return;          /* hoechstens einmal pro Frame arbeiten */
    if (!g_last_tick) logf_("Spiel-Thread-Hook aktiv.");
    g_last_tick = now;
    char* me = *(char* volatile*)(g_base + RVA_PLAYER_GLOBAL);
    g_local_level = *(uint32_t*)(((char* (*)(void))(g_base + RVA_GAMEFLAGS_GET))() + 0x2C);
    static LONG seen_epoch;
    if (me != g_tick_player || seen_epoch != g_level_epoch) { g_tick_player = me; g_player_since = now; seen_epoch = g_level_epoch; }
    g_player_since_g = (me && !in_main_menu(me)) ? g_player_since : now;
    update_ghost();
    { static ULONGLONG ts; if (now - ts > 200) { ts = now; save_sync_tick(); prog_sync_tick(); } }
    rq_tick();
    evq_tick();
    gq_tick();
    tp_tick(now);
    {   /* Fernsteuerung fuer Tests: Konsolenbefehle aus coopmod_cmd.txt ausfuehren (alle 0,5 s), Datei danach loeschen */
        static ULONGLONG tc;
        if (now - tc > 500) {
            tc = now;
            for (int which = 0; which < 2; which++) {
            char fn[MAX_PATH]; snprintf(fn, sizeof fn, "%s%s", g_dir, which ? (g_is_host ? "coopmod_cmd_host.txt" : "coopmod_cmd_gast.txt") : "coopmod_cmd.txt");
            FILE* f = fopen(fn, "r");
            if (f) {
                char line[512]; typedef void (*exec_t)(void*, const char*, int, void*, void*);
                while (fgets(line, sizeof line, f)) {
                    size_t n = strlen(line); while (n && (line[n-1] == '\n' || line[n-1] == '\r')) line[--n] = 0;
                    if (n && !strcmp(line, "coop_xtrace")) { logf_("Befehl: %s", line); g_xtrace_req = 1; }
                    else if (n && !strncmp(line, "coop_snap", 9)) { logf_("Befehl: %s", line); diag_snap(atoi(line + 9)); }
                    else if (n) { logf_("Befehl: %s", line); ((exec_t)(g_base + RVA_EXEC_CMD))(NULL, line, 0, NULL, NULL); }
                }
                fclose(f); DeleteFileA(fn);
            }
            }
        }
    }
    if (g_diag_actors == 3) {   /* Gegner-Tabelle jede Sekunde: Besitz, eingefroren, Position, Zustand, Animation, Abgleich */
        static ULONGLONG td;
        if (now - td > 1000 && me && !in_main_menu(me)) {
            td = now;
            AcquireSRWLockShared(&g_act_lock);
            for (int i = 0; i < g_nactors; i++) {
                actor_t* t = &g_actors[i]; char* a = t->obj;
                if (now - t->last_seen > 1000 || !readable(a, 0x600)) continue;
                float dx = *(float*)(a + 0x20) - *(float*)(me + 0x20), dz = *(float*)(a + 0x28) - *(float*)(me + 0x28);
                if (dx*dx + dz*dz > 2500.0f * 2500.0f) continue;
                uint32_t vt = (uint32_t)(t->vt - g_base + 0x140000000ull); int16_t sx = (int16_t)lrintf(t->sx), sy = (int16_t)lrintf(t->sy), sz = (int16_t)lrintf(t->sz);
                long age = -1; float rdist = -1; int ranim = -9, raseq = -1;
                for (int k = 0; k < g_rstate_n; k++) { rstate_t* r = &g_rstate[k];
                    if (r->vt == vt && r->sx == sx && r->sy == sy && r->sz == sz) { age = (long)(now - r->t); rdist = sqrtf((r->x - *(float*)(a + 0x20)) * (r->x - *(float*)(a + 0x20)) + (r->z - *(float*)(a + 0x28)) * (r->z - *(float*)(a + 0x28))); ranim = r->anim; raseq = r->aseq; break; } }
                logf_("T #%d %s eigen=%d frz=%d pos=(%.0f %.0f %.0f) Zust=%d Leben=%.0f Anim=%d(merk %d seq %d) | Partnerdaten Alter=%ld Abst=%.0f Anim=%d seq=%d angewandt=%d",
                      i, class_name(t->vt), t->own, t->frozen, *(float*)(a + 0x20), *(float*)(a + 0x24), *(float*)(a + 0x28), *(int*)(a + 0x300), *(float*)(a + 0x2D8),
                      *(int*)(a + 0x438 + 0x50), t->anim, t->aseq, age, rdist, ranim, raseq, t->applied_aseq);
            }
            ReleaseSRWLockShared(&g_act_lock);
        }
    }
    {   /* Variante aus Datei lesen (alle 0,5 s); Bit 0 = Quaternion-Konvention fuer die Partnerwaffe */
        static ULONGLONG tv;
        if (now - tv > 500) {
            tv = now; char fn[MAX_PATH]; snprintf(fn, sizeof fn, "%scoopmod_variant.txt", g_dir);
            FILE* f = fopen(fn, "r"); int v;
            if (f) { if (fscanf(f, "%d", &v) == 1 && v != g_variant) { g_variant = v; logf_("Diagnose-Variante %d", v); } fclose(f); }
        }
    }
    if (g_diag) diag_dump_player();
    int partner_ok = g_remote_time && now - g_remote_time < 3000 && g_remote.has_player;
    static ULONGLONG last_diag;
    if (g_anim_mode == 0 && !g_ghost && now - last_diag > 5000) {
        last_diag = now;
        logf_("Keine Partnerfigur: Spieler=%p, Partner ok=%d, Menue=%d, seit %llu ms", me, partner_ok, me ? in_main_menu(me) : -1, now - g_player_since);
    }
    if (g_anim_mode == 0 && me && !g_ghost && partner_ok && !in_main_menu(me) && !(g_remote.x > 230 && g_remote.x < 234 && g_remote.z < -3467 && g_remote.z > -3471) && now - g_player_since > 2000 && now - g_last_spawn_try > 5000) {
        g_last_spawn_try = now;
        const float* mf = (const float*)me;
        logf_("Erzeuge Partnerfigur (ich bei x=%.0f y=%.0f z=%.0f)...", mf[8], mf[9], mf[10]);
        spawn_ghost_nocheat();
        logf_(g_ghost ? "Partnerfigur automatisch erzeugt." : "Automatisches Erzeugen fehlgeschlagen.");
    }
}
static void hook_pump(void) { g_orig_pump(); game_tick(); }
static int hook_poll(void* ev) { int r = g_orig_poll(ev); if (!r) game_tick(); return r; }

static void hook_iat(void) {
    void** p1 = (void**)(g_base + RVA_IAT_PUMPEVENTS); void** p2 = (void**)(g_base + RVA_IAT_POLLEVENT);
    DWORD old;
    VirtualProtect(p1, 8, PAGE_READWRITE, &old); g_orig_pump = (pump_t)*p1; *p1 = (void*)hook_pump; VirtualProtect(p1, 8, old, &old);
    VirtualProtect(p2, 8, PAGE_READWRITE, &old); g_orig_poll = (poll_t)*p2; *p2 = (void*)hook_poll; VirtualProtect(p2, 8, old, &old);
}

/* ---------- Diagnose: Hardware-Datenhaltepunkte -> wer liest Animationsdaten? ---------- */
#define TR_MAX 512
typedef struct { uintptr_t rip, c1, c2, c3; volatile LONG count; int dr; } tr_ent_t;
static tr_ent_t g_tr[TR_MAX]; static volatile LONG g_tr_n; static volatile int g_tr_active;
static uintptr_t g_tr_addr[4];
static DWORD64 g_tr_dr7;

static uintptr_t unwind_one(CONTEXT* c) {
    DWORD64 ib; PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(c->Rip, &ib, NULL);
    if (!fe) { c->Rip = *(DWORD64*)c->Rsp; c->Rsp += 8; return c->Rip; }
    void* hd; DWORD64 ef;
    RtlVirtualUnwind(0, ib, c->Rip, fe, c, &hd, &ef, NULL);
    return c->Rip;
}
static LONG CALLBACK tr_handler(EXCEPTION_POINTERS* ep) {
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP) return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT* cx = ep->ContextRecord;
    DWORD64 dr6 = cx->Dr6;
    if (!(dr6 & 0xF)) return EXCEPTION_CONTINUE_SEARCH;
    int dr = (dr6 & 1) ? 0 : (dr6 & 2) ? 1 : (dr6 & 4) ? 2 : 3;
    cx->Dr6 = 0; cx->EFlags |= 0x10000;   /* RF: Ausfuehrungs-Haltepunkt nicht sofort erneut ausloesen */
    if (g_tr_active) {
        uintptr_t rip = cx->Rip, c1 = 0, c2 = 0, c3 = 0;
        CONTEXT u = *cx;
        if (rip - g_base < 0x1100000) {
            c1 = unwind_one(&u); if (c1 - g_base < 0x1100000) { c2 = unwind_one(&u); if (c2 - g_base < 0x1100000) c3 = unwind_one(&u); }
        }
        LONG n = g_tr_n; int found = 0;
        for (LONG i = 0; i < n && i < TR_MAX; i++)
            if (g_tr[i].rip == rip && g_tr[i].c1 == c1 && g_tr[i].dr == dr) { InterlockedIncrement(&g_tr[i].count); found = 1; break; }
        if (!found) {
            LONG i = InterlockedIncrement(&g_tr_n) - 1;
            if (i < TR_MAX) { g_tr[i].rip = rip; g_tr[i].c1 = c1; g_tr[i].c2 = c2; g_tr[i].c3 = c3; g_tr[i].dr = dr; g_tr[i].count = 1; }
        }
    }
    return EXCEPTION_CONTINUE_EXECUTION;
}
static void tr_set_all_threads(int enable) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te = { sizeof te }; DWORD me = GetCurrentThreadId(), pid = GetCurrentProcessId(); int cnt = 0;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == me) continue;
        HANDLE th = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID);
        if (!th) continue;
        SuspendThread(th);
        CONTEXT c = {0}; c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
        if (GetThreadContext(th, &c)) {
            if (enable) {
                c.Dr0 = g_tr_addr[0]; c.Dr1 = g_tr_addr[1]; c.Dr2 = g_tr_addr[2]; c.Dr3 = g_tr_addr[3];
                /* L0-L3 an; RW=11 (Lesen/Schreiben), LEN: DR0/DR1 4 Byte (11), DR2/DR3 8 Byte (10) */
                c.Dr7 = g_tr_dr7 ? g_tr_dr7 : (0x55 | (0xDull << 16) | (0xDull << 20) | (0xDull << 24) | (0xDull << 28));  /* Standard: nur Schreibzugriffe, je 4 Byte */
            } else { c.Dr0 = c.Dr1 = c.Dr2 = c.Dr3 = 0; c.Dr7 = 0; }
            c.Dr6 = 0;
            if (SetThreadContext(th, &c)) cnt++;
        }
        ResumeThread(th); CloseHandle(th);
    }
    CloseHandle(snap);
    logf_("Diagnose-Trace: Haltepunkte %s in %d Threads.", enable ? "gesetzt" : "entfernt", cnt);
}
static void tr_log_new(LONG* shown) {
    LONG n = g_tr_n; if (n > TR_MAX) n = TR_MAX;
    for (; *shown < n; (*shown)++) {
        int k = g_tr[*shown].dr; char* a = (char*)(g_tr_addr[k] - 0x2D8);
        logf_("TRACE Gegner %d (%s, Leben jetzt %.1f) rip=%llx aus %llx <- %llx <- %llx", k, readable(a, 0x400) ? class_name(*(uintptr_t*)a) : "?",
              readable(a, 0x400) ? *(float*)(a + 0x2D8) : -1.0f,
              (unsigned long long)(g_tr[*shown].rip - g_base + 0x140000000ull),
              (unsigned long long)(g_tr[*shown].c1 ? g_tr[*shown].c1 - g_base + 0x140000000ull : 0),
              (unsigned long long)(g_tr[*shown].c2 ? g_tr[*shown].c2 - g_base + 0x140000000ull : 0),
              (unsigned long long)(g_tr[*shown].c3 ? g_tr[*shown].c3 - g_base + 0x140000000ull : 0));
    }
}
static void run_trace(void) {
    static int done; if (done) return;
    char* p0 = *(char* volatile*)(g_base + RVA_PLAYER_GLOBAL);
    if (!p0 || !readable(p0, 0x600) || in_main_menu(p0)) return;
    done = 1;
    /* 5 Minuten lang: jede Sekunde die 4 naechsten lebenden Gegner (Leben > 1, < 2500) beobachten.
       Wer schreibt ihre Lebenspunkte (+0x2D8)? */
    logf_("Diagnose-Trace laeuft 5 Minuten. Bitte Gegner angreifen und toeten.");
    PVOID h = AddVectoredExceptionHandler(1, tr_handler);
    g_tr_active = 1;
    LONG shown = 0; char* cur[4] = {0};
    for (int it = 0; it < 600; it++) {
        Sleep(500);
        tr_log_new(&shown);
        if (it % 2) continue;
        char* p = *(char* volatile*)(g_base + RVA_PLAYER_GLOBAL);
        if (!p || !readable(p, 0x600) || in_main_menu(p)) continue;
        char* tg[4] = {0}; float bd[4] = { 1e30f, 1e30f, 1e30f, 1e30f };
        ULONGLONG now = GetTickCount64();
        for (int i = 0; i < g_nactors; i++) {
            char* a = g_actors[i].obj;
            if (now - g_actors[i].last_seen > 3000 || !readable(a, 0x400) || *(float*)(a + 0x2D8) <= 1.0f) continue;
            float dx = *(float*)(a + 0x20) - *(float*)(p + 0x20), dy = *(float*)(a + 0x24) - *(float*)(p + 0x24), dz = *(float*)(a + 0x28) - *(float*)(p + 0x28);
            float d = dx*dx + dy*dy + dz*dz;
            if (d > 2500.0f * 2500.0f) continue;
            for (int k = 0; k < 4; k++) if (d < bd[k]) { for (int m = 3; m > k; m--) { bd[m] = bd[m-1]; tg[m] = tg[m-1]; } bd[k] = d; tg[k] = a; break; }
        }
        if (!tg[0]) continue;
        if (!memcmp(tg, cur, sizeof tg)) continue;
        memcpy(cur, tg, sizeof tg);
        for (int k = 0; k < 4; k++) {
            g_tr_addr[k] = (uintptr_t)(tg[k] ? tg[k] : tg[0]) + 0x2D8;
            if (tg[k]) logf_("Diagnose-Trace: beobachte Gegner %d: %p %s Leben %.0f Abstand %.0f", k, tg[k], class_name(*(uintptr_t*)tg[k]), *(float*)(tg[k] + 0x2D8), sqrtf(bd[k]));
        }
        tr_set_all_threads(1);
    }
    tr_set_all_threads(0); g_tr_active = 0;
    Sleep(200);
    RemoveVectoredExceptionHandler(h);
    LONG n = g_tr_n; if (n > TR_MAX) n = TR_MAX;
    static const char* nm[4] = { "Leben+2D8", "Zustand+300", "Flags+290", "Frei" };
    logf_("Diagnose-Trace: %ld Stellen", n);
    for (LONG i = 0; i < n; i++)
        logf_("TRACE %s rip=%llx aus %llx <- %llx <- %llx  x%ld", nm[g_tr[i].dr], (unsigned long long)(g_tr[i].rip - g_base + 0x140000000ull),
              (unsigned long long)(g_tr[i].c1 ? g_tr[i].c1 - g_base + 0x140000000ull : 0),
              (unsigned long long)(g_tr[i].c2 ? g_tr[i].c2 - g_base + 0x140000000ull : 0),
              (unsigned long long)(g_tr[i].c3 ? g_tr[i].c3 - g_base + 0x140000000ull : 0), g_tr[i].count);
}

/* Diagnose: Ausfuehrungs-Haltepunkte (wer ruft die Pickup-Funktion 0x1403397D0 und das Entfernen 0x140312650 auf?) */
static void run_xtrace(void) {
    g_tr_addr[0] = g_base + 0x3397D0; g_tr_addr[1] = g_base + 0x312650; g_tr_addr[2] = g_base + 0x3397D0; g_tr_addr[3] = g_base + 0x3397D0;
    g_tr_dr7 = 0x5;   /* L0, L1, Ausfuehrung */
    g_tr_n = 0;
    logf_("Ausfuehrungs-Trace 15 s ...");
    PVOID h = AddVectoredExceptionHandler(1, tr_handler);
    g_tr_active = 1; tr_set_all_threads(1);
    Sleep(15000);
    tr_set_all_threads(0); g_tr_active = 0; Sleep(200);
    RemoveVectoredExceptionHandler(h); g_tr_dr7 = 0;
    LONG n = g_tr_n; if (n > TR_MAX) n = TR_MAX;
    for (LONG i = 0; i < n; i++)
        logf_("XTRACE %s aus %llx <- %llx <- %llx  x%ld", g_tr[i].dr == 0 ? "Pickup" : "Entfernen",
              (unsigned long long)(g_tr[i].c1 ? g_tr[i].c1 - g_base + 0x140000000ull : 0),
              (unsigned long long)(g_tr[i].c2 ? g_tr[i].c2 - g_base + 0x140000000ull : 0),
              (unsigned long long)(g_tr[i].c3 ? g_tr[i].c3 - g_base + 0x140000000ull : 0), g_tr[i].count);
    logf_("Ausfuehrungs-Trace fertig (%ld Stellen).", n);
}
static DWORD WINAPI worker(LPVOID _) {
    hook_iat();
    if (!setup_net()) return 0;
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(g_base + ((IMAGE_DOS_HEADER*)g_base)->e_lfanew);
    logf_("Spielbasis %p, Build %08lx, spawnobj-Hook %s, Level-Hook %s, Render-Hook %s, Job-Hook %s, KI-Hook %s, Schaden-Hooks %d/37, Anim-Hook %d, Schuss-Hooks %d/60, Objekt-Hooks %d/14+%d, Gutschrift-Hook %d, Soul-Hooks %d+%d, Lebensenergie-Hook %d+%d, Treffer-Hook %d, Topf-Hook %d, Kisten-Hook %d, Fallen-Hooks %d/15, anim_mode %d", (void*)g_base, nt->FileHeader.TimeDateStamp, g_orig_spawnobj ? "aktiv" : "NICHT aktiv", (g_orig_lvl[0] && g_orig_lvl[1] && g_orig_lvl[2] && g_orig_lvl[3]) ? "aktiv" : "NICHT vollstaendig aktiv", g_orig_render ? "aktiv" : "NICHT aktiv", g_orig_jobs ? "aktiv" : "NICHT aktiv", g_orig_aitick ? "aktiv" : "NICHT aktiv", g_dmg_hooks, g_setanim_ok, g_fire_hooks, g_nodekill_hooks, g_nodeproc_ok, g_resadd_ok, g_orig_dscol != NULL, g_dsproc_ok, g_orb_ok, g_orb2_ok, g_phit_ok, g_expl_ok, g_push_ok, g_trap_ok, g_anim_mode);
    ULONGLONG next_log = GetTickCount64() + 1000; uint32_t last_recv = 0;
    for (;;) {
        Sleep(50);                       /* 20 Pakete pro Sekunde */
        net_pump();
        if (g_trace) run_trace();
        if (g_xtrace_req) { g_xtrace_req = 0; run_xtrace(); }
        if (GetTickCount64() < next_log) continue;
        next_log += 1000;
        player_xform_t t; int me = read_local(&t);
        ULONGLONG age = g_remote_time ? GetTickCount64() - g_remote_time : 0;
        { static int k; if (++k % 5 == 0) logf_("Render-Hook: %ld Aufrufe, %ld Partner-Zeichnungen, Text-Rueckruf %ld", g_rcalls, g_rdraws, g_txt_calls); }
        if (!g_have_peer || !g_remote_time) { logf_("Warte auf %s...", g_is_host ? "Gast" : "Host"); continue; }
        if (age > 3000) { logf_("Keine Daten seit %llu ms", age); continue; }
        char mine[96] = "kein Spieler", other[96] = "kein Spieler";
        if (me) snprintf(mine, sizeof mine, "x=%.0f y=%.0f z=%.0f", t.x, t.y, t.z);
        if (g_remote.has_player) snprintf(other, sizeof other, "x=%.0f y=%.0f z=%.0f Blick=%.0f", g_remote.x, g_remote.y, g_remote.z, g_remote.yaw * 57.29578f);
        float dist = (me && g_remote.has_player) ? sqrtf((t.x-g_remote.x)*(t.x-g_remote.x)+(t.y-g_remote.y)*(t.y-g_remote.y)+(t.z-g_remote.z)*(t.z-g_remote.z)) : -1;
        { char* gg = g_ghost; if (gg && readable(gg, 0x30)) { float* gf = (float*)gg; logf_("Geist steht bei x=%.0f y=%.0f z=%.0f", gf[8], gf[9], gf[10]); } }
        logf_("Ich: %s | Partner: %s | Abstand %.0f | %u Pakete/s | Level ich %u, Partner %u", mine, other, dist, g_recv_count - last_recv, g_local_level, g_remote.level_id);
        last_recv = g_recv_count;
    }
    return 0;
}

static void install(void) {
    GetModuleFileNameA(NULL, g_dir, MAX_PATH);
    char* s = strrchr(g_dir, '\\'); if (s) s[1] = 0;
    g_base = (uintptr_t)GetModuleHandleA(NULL);
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(g_base + ((IMAGE_DOS_HEADER*)g_base)->e_lfanew);
    if (nt->FileHeader.TimeDateStamp != EXPECTED_TIMESTAMP) return;   /* unbekannte Spielversion: nichts tun */
    void** vt = (void**)(g_base + RVA_PLAYER_VTABLE);
    void (*th[NUM_HOOKED_SLOTS])(void) = { thunk0, thunk1, thunk2, thunk3 };
    DWORD old;
    VirtualProtect(vt, sizeof(void*) * NUM_HOOKED_SLOTS, PAGE_READWRITE, &old);
    for (int i = 0; i < NUM_HOOKED_SLOTS; i++) { g_orig[i] = vt[i]; vt[i] = (void*)th[i]; }
    VirtualProtect(vt, sizeof(void*) * NUM_HOOKED_SLOTS, old, &old);
    fn4_t* sp = (fn4_t*)(g_base + RVA_SPAWNOBJ_PTR); fn4_t* fp = (fn4_t*)(g_base + RVA_FACTORY_PTR);
    if ((uintptr_t)*sp == g_base + 0x337C30 && (uintptr_t)*fp == g_base + 0x331490) {
        g_orig_spawnobj = *sp; *sp = hook_spawnobj;
        g_orig_factory = *fp; *fp = hook_factory;
    }
    uintptr_t sites[4]   = { g_base + RVA_CALL_LEVELCHG, g_base + RVA_CALL_RESTART, g_base + RVA_CALL_LOADOBJ_1, g_base + RVA_CALL_LOADOBJ_2 };
    uintptr_t targets[4] = { g_base + RVA_LEVELCHG, g_base + RVA_RESTART, g_base + RVA_INITLEVEL, g_base + RVA_INITLEVEL };
    void (*thunks[4])(void) = { thunk_lvl0, thunk_lvl1, thunk_lvl2, thunk_lvl3 };
    for (int i = 0; i < 4; i++)
        if (*(uint8_t*)sites[i] == 0xE8 && sites[i] + 5 + *(int32_t*)(sites[i] + 1) == targets[i])
            patch_call_near(sites[i], (void*)thunks[i], &g_orig_lvl[i]);
    {
        uintptr_t site = g_base + RVA_CALL_RENDERSKIN;
        if (*(uint8_t*)site == 0xE8 && site + 5 + *(int32_t*)(site + 1) == g_base + RVA_RENDERSKIN)
            patch_call_near(site, (void*)hook_render_player, (void**)&g_orig_render);
        {   /* alle Aufrufe der Zeichenfunktion fuer starre Modelle (0x1404967B0) */
            static const uint32_t ss[] = { 0x2DE50F, 0x311912, 0x32606F, 0x337BDE, 0x358FCD, 0x474A13, 0x47C8B9, 0x47CA4E, 0x4A5CE9, 0x4A5DB0 };
            for (int i = 0; i < 10; i++) {
                uintptr_t a = g_base + ss[i];
                if (*(uint8_t*)a == 0xE8 && a + 5 + *(int32_t*)(a + 1) == g_base + 0x4967B0u)
                    patch_call_near(a, (void*)hook_static_draw, (void**)&g_orig_sdraw);
            }
            /* Handwaffen immer an den Hook geben (der entscheidet selbst, ob die eigene Waffe sichtbar ist) */
            uint8_t* j = (uint8_t*)(g_base + 0x474A07); DWORD op;
            if (g_orig_sdraw && j[0] == 0x75 && j[1] == 0x0F && VirtualProtect(j, 2, PAGE_EXECUTE_READWRITE, &op)) {
                j[0] = 0x90; j[1] = 0x90; VirtualProtect(j, 2, op, &op); FlushInstructionCache(GetCurrentProcess(), j, 2);
                logf_("Handwaffen-Zeichnung umgeleitet.");
            }
        }
        uintptr_t sa = g_base + RVA_CALL_AITICK;
        if (*(uint8_t*)sa == 0xE8 && sa + 5 + *(int32_t*)(sa + 1) == g_base + RVA_AITICK)
            patch_call_near(sa, (void*)hook_aitick, (void**)&g_orig_aitick);
        {   /* alle 37 Aufrufe der Schadensverarbeitung */
            static const uint32_t ds[] = { DMG_SITES };
            int ok = 0;
            for (int i = 0; i < (int)(sizeof ds / sizeof ds[0]); i++) {
                uintptr_t a = g_base + ds[i];
                if (*(uint8_t*)a == 0xE8 && a + 5 + *(int32_t*)(a + 1) == g_base + RVA_DAMAGE)
                    ok += patch_call_near(a, (void*)hook_dmg, (void**)&g_orig_dmg);
            }
            g_dmg_hooks = ok;
        }
        g_setanim_ok = install_setanim_hook();
        {
            static const uint32_t ks[] = { NODEKILL_SITES };
            for (int i = 0; i < (int)(sizeof ks / sizeof ks[0]); i++) {
                uintptr_t a = g_base + ks[i];
                if (*(uint8_t*)a == 0xE8 && a + 5 + *(int32_t*)(a + 1) == g_base + RVA_NODEKILL)
                    g_nodekill_hooks += patch_call_near(a, (void*)hook_nodekill, (void**)&g_orig_nodekill);
            }
            static const uint32_t kp[] = { NODEKILL_PICK_SITES };
            for (int i = 0; i < (int)(sizeof kp / sizeof kp[0]); i++) {
                uintptr_t a = g_base + kp[i];
                if ((*(uint8_t*)a == 0xE8 || *(uint8_t*)a == 0xE9) && a + 5 + *(int32_t*)(a + 1) == g_base + RVA_NODEKILL)
                    g_nodekill_hooks += patch_call_near(a, (void*)hook_nodekill_pick, (void**)&g_orig_nodekill);
            }
            if (g_orig_nodekill) g_nodeproc_ok = install_nodeproc_hook();
            install_res_hooks();
            install_ev_hook();
            install_orb_hook();
            install_phit_hook();
            install_obj_hooks();
            install_trap_hooks();
        }
        {
            static const uint32_t fs[] = { FIRE_SITES };
            for (int i = 0; i < (int)(sizeof fs / sizeof fs[0]); i++) {
                uintptr_t a = g_base + fs[i];
                if (*(uint8_t*)a == 0xE8 && a + 5 + *(int32_t*)(a + 1) == g_base + RVA_FIRE)
                    g_fire_hooks += patch_call_near(a, (void*)hook_fire, (void**)&g_orig_fire);
            }
        }
        uintptr_t sj = g_base + RVA_CALL_JOBS;
        if (*(uint8_t*)sj == 0xE8 && sj + 5 + *(int32_t*)(sj + 1) == g_base + RVA_JOBS)
            patch_call_near(sj, (void*)hook_jobs, (void**)&g_orig_jobs);
    }
    CreateThread(NULL, 0, worker, NULL, 0, NULL);
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID r) {
    if (reason == DLL_PROCESS_ATTACH) { DisableThreadLibraryCalls(h); install(); }
    return TRUE;
}
