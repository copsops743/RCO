// ============================================================================
//  bots.h - клиентские боты для режимов с командами (TDM).
//  Бот существует, только пока в комнате один настоящий игрок. Зашёл второй - бот исчезает,
//  остался один - бот снова появляется. Убили бота - через пару секунд появляется новый.
//
//  Как это работает: создаём "поддельного" Photon-игрока и вызываем события входа игрока
//  в комнату (PunCallbacksService.OnPlayerEnteredRoom). Игра сама делает для него PlayerHandler,
//  PlayerApi, команду и модель из префаба. Двигаем бота через поля PlayerSynchronizer
//  (CurrentplayerPosition / CurrentplayerRotation), как будто это сетевой игрок.
//  Урон по боту ловим в хуках попаданий, урон по игроку наносим через SpawnObjectHandler.MakeHit.
//
//  Защита: перед первым появлением бота создаётся файл bots.guard; если игра упала - при
//  следующем запуске боты будут выключены один раз (как guard самого мода).
//  Подключается в main.cpp внутри одной единицы трансляции (использует её статические функции).
// ============================================================================
#pragma once
#include <signal.h>
#include <ucontext.h>
#include <fcntl.h>
#include <unistd.h>
#include <dlfcn.h>
#include <unordered_map>
#include <queue>
#include <vector>
#include <algorithm>

static const bool  BOTS_ENABLED     = true;
static const int   BOT_LEVEL        = 2;      // сложность: 1 - лёгкий, 2 - средний, 3 - сильный (влияет на скорость, реакцию, меткость)
constexpr float botLvl(float easy, float normal, float hard) { return BOT_LEVEL <= 1 ? easy : (BOT_LEVEL >= 3 ? hard : normal); }
static const int   BOT_ACTOR_BASE   = 9000;   // номера Photon-игроков для ботов (настоящие - маленькие)
static const float BOT_HP           = 100.f;
static const float BOT_SPEED        = botLvl(3.6f, 4.2f, 5.0f);   // м/с
static const float BOT_SIGHT        = botLvl(16.f, 22.f, 30.f);   // радиус видимости, м: дальше бот вас не замечает (лёгкий / средний / сильный)
static const float BOT_SIGHT_TRACK  = 1.3f;   // уже заметив вас, бот не теряет вас из виду, пока вы в пределах BOT_SIGHT * это число
static const float BOT_RANGE        = BOT_SIGHT;   // дальность стрельбы = радиус видимости
static const float BOT_REACTION     = botLvl(0.70f, 0.45f, 0.28f);  // задержка реакции: сколько секунд бот "замечает" вас, прежде чем начать стрелять
static const float BOT_FIRE_EVERY   = 0.65f;  // (не используется, оставлено для совместимости)
static const float BOT_SHOT_GAP     = 0.13f;  // секунд между выстрелами в очереди
static const float BOT_BURST_PAUSE  = botLvl(0.8f, 0.5f, 0.3f);   // пауза между очередями (макс.; реальная случайная от 40% до 100%)
static const int   BOT_MAG          = 30;     // патронов в магазине (0 - бесконечно)
static const float BOT_RELOAD       = botLvl(3.0f, 2.2f, 1.6f);   // секунд перезарядки
static const float BOT_HIT_CHANCE   = botLvl(0.20f, 0.35f, 0.48f);  // шанс попадания по вам
static const float BOT_DMG_MIN      = 6.f, BOT_DMG_MAX = 12.f;
static const float BOT_RESPAWN_WAIT = 3.f;    // пауза до появления нового бота
static const float BOT_RADAR_PERIOD = 40.f;   // раз в столько секунд без новостей бот получает ОЧЕНЬ приблизительную догадку, где вы (0 - никогда: ищет только сам)
static const float BOT_RADAR_ERR    = 20.f;   // погрешность этой догадки, метров
static const float BOT_FOV_DEG      = 110.f;  // половина поля зрения: сзади бот вас не замечает (ближе 7 м замечает всегда)
static const float BOT_STUCK_RESPAWN= 18.f;   // если бот совсем не может двигаться столько секунд - он пересоздаётся (без телепортов)
static const float BOT_STEP_UP      = 1.1f;   // на какую высоту бот поднимается за шаг (1.1 = один блок; 2.1 = два блока)
static const float BOT_DROP_MAX     = 6.0f;   // с какой высоты бот готов спрыгнуть
static const float BOT_EYE          = 1.6f;   // высота глаз над землёй
static const float BOT_START_DELAY = 25.f;   // бот не появляется раньше, чем через столько секунд после вашего спавна (чтобы не мешать началу раунда)
static const bool  BOT_ALLY_ENABLED = true;   // второй бот - союзник в вашей команде (сражается с вражеским ботом, иначе идёт рядом с вами)
static const bool  BOT_FIRE_FX      = true;   // показывать вспышку/анимацию стрельбы (событие OnFire)

// ---- данные навигации одного бота (раньше были глобальными: бот был один) ----
struct BotNavNode { float g; int px, pz; float y; bool closed; long long parent; };
struct BotNavOpen { float f; long long key; bool operator<(const BotNavOpen& o) const { return f > o.f; } };
struct BotNavData {
    std::unordered_map<long long, BotNavNode> nodes; std::priority_queue<BotNavOpen> open;
    bool planning = false; int goalX = 0, goalZ = 0, expanded = 0, fails = 0; float goalY = 0.f;
    std::vector<V3> path; size_t idx = 0; double plannedAt = 0; V3 plannedGoal{0, 0, 0};
};
struct BotState {
    BotNavData nav; bool isAlly = false;
    std::string team, teamNote; bool teamSet = false;                   // команда бота и результат её назначения
    double losT = 0, candT = 0, infoT = 0, ensureT = 0; bool losNowC = false, losP = false, losO = false;
    V3 hurtFrom{0, 0, 0}; bool hurtBot = false;
    bool active = false, placed = false, spawned = false;
    int actor = 0; uint32_t gc = 0;
    void *player = nullptr, *soh = nullptr, *sync = nullptr;
    float hp = BOT_HP, phase = 0.f;
    V3 pos{0, 0, 0};
    double bornT = 0, lastAiT = 0, nextFireT = 0, fxOffT = 0, spawnT = 0, resolveT = 0;
    void *ips = nullptr, *sis = nullptr, *sps = nullptr;
    int attempt = 0;
    V3 detour{0, 0, 0}, refPos{0, 0, 0}; double detourUntil = 0, refT = 0; float noProg = 0.f;
    double turnUntil = 0; float turnYaw = 0.f;                      // реакция "резко повернулся на выстрел/шум"
    bool fxOn = false; double lastSeeNowT = 0, reloadUntil = 0, lastRadarT = 0; int mag = BOT_MAG; int localSearches = 0;
    int brain = 0; V3 cover{0, 0, 0}, reposSpot{0, 0, 0}, lastSeen{0, 0, 0}; bool hasSeen = false;                  // 0 бой/поиск, 1 отступление, 2 смена позиции
    double lastSeenT = 0, lastNoiseT = 0, lastHurtT = 0, hurtHandledT = 0, retreatUntil = 0, nextRetreatT = 0, nextReposT = 0, reposT = 0;
    float stuck = 0.f, pSpeed = 0.f, vx = 0.f, vz = 0.f, yaw = 0.f;
    bool yawInit = false, pathMode = false; int strafeDir = 1;
    double nextStrafeFlip = 0, lastFlipT = 0, losLostSince = 0, losGotSince = 0;
    V3 prevEye{0, 0, 0}; double prevEyeT = 0;
    double losSeenSince = 0, nextBurstT = 0, nextShotT = 0; bool inBurst = false; int burstLeft = 0; int replans = 0;
    void *ctx = nullptr, *papi = nullptr, *ph = nullptr;
    bool handlerAdded = false;
};
// Боты: слот 0 - враг (команда, противоположная вашей), слот 1 - союзник (ваша команда). Весь код работает с "текущим ботом" g_bot -
// это макрос на выбранный слот (bots_set_slot), поэтому остальные функции почти не менялись.
static const int BOT_SLOTS = 2;
static BotState g_botSlots[BOT_SLOTS];
static int g_slot = 0;
static BotState* g_botP = &g_botSlots[0];
#define g_bot (*g_botP)
static void bots_set_slot(int i) { g_slot = i; g_botP = &g_botSlots[i]; }
static double g_slotNext[BOT_SLOTS] = {0, 0}; static int g_slotFails[BOT_SLOTS] = {0, 0}; static bool g_slotDead[BOT_SLOTS] = {false, false};
static std::string g_slotInfo[BOT_SLOTS];
static bool g_allyOff = false;
#define g_botNextSpawnT (g_slotNext[g_slot])
#define g_botFails (g_slotFails[g_slot])
#define g_botDead (g_slotDead[g_slot])
#define g_navNodes (g_bot.nav.nodes)
#define g_navOpen (g_bot.nav.open)
#define g_navPlanning (g_bot.nav.planning)
#define g_navGoalX (g_bot.nav.goalX)
#define g_navGoalZ (g_bot.nav.goalZ)
#define g_navGoalY (g_bot.nav.goalY)
#define g_navExpanded (g_bot.nav.expanded)
#define g_navFails (g_bot.nav.fails)
#define g_navPath (g_bot.nav.path)
#define g_navIdx (g_bot.nav.idx)
#define g_navPlannedAt (g_bot.nav.plannedAt)
#define g_navPlannedGoal (g_bot.nav.plannedGoal)
static int g_botSeq = 0;
static double g_botMgrT = 0;
static bool g_botsOk = false, g_botsDisabled = false, g_botKick = false;
static bool g_botGuardArmed = false, g_botGuardCleared = false;
static std::string g_botGuard, g_botWhy;
static void* g_botLastPacket = nullptr;
static double g_botReadyAt = 0; static float g_botPrevY = 1e9f;

static void *kBPlayer, *kBHP, *kBSOH, *kBSync, *kBHC, *kBRoomInfo, *kBPunCB;
static void *mi_BPlCtor4, *mi_BPlSetUid, *mi_BPlProps, *mi_BRoomCount, *mi_BRoomProps;
static void* kBRoom;
static void *kBPC, *kBDI, *kBSIS, *kBIPS, *kBPS;
static void *mi_BPCInst, *mi_BDITry, *mi_BSISSpawn, *mi_BPSGet, *mi_BPSTryGet;
static int off_BPCDi = -1, off_BSISPlayers = -1, off_BSOHPlayer = -1, off_BPApiSpawnsSvc = -1, off_BPApiSpawnsCtx = -1, off_BSPSPlayers = -1;
static void *kBPApi, *kBSPS, *kBPSC, *mi_BPApiGetSpawns, *mi_BSPSGetCtx;
static std::string g_botDiag;
static void *mi_BSOHGet, *mi_BSOHMakeHit, *mi_BSOHPid, *mi_BSOHDead, *mi_BSyncFire;
static void *mi_BPunEnter, *mi_BPunLeft, *mi_BPunJoined;
static void* mi_BSyncPos = nullptr; static int off_BSyncPH = -1; static bool g_botPosBroken = false;
static int off_BSOHInit = -1, off_BSOHPH = -1, off_BPApiTeam = -1, off_BSPSTeams = -1;
static void *kBPHc, *mi_BPHGet, *mi_BPCAdd, *mi_BPCDisc, *mi_BSyncSetPH;
static bool g_botHandlerFound = false;
static int off_BSync = -1, off_BSyncPos = -1, off_BSyncRot = -1, off_BSyncVel = -1, off_BSyncWpn = -1, off_BHCAvatar = -1;
static int off_BHPPid = -1, off_BHPDmg = -1, off_BHPWpn = -1, off_BHPShoot = -1, off_BHPHit = -1, off_BHPCol = -1, off_BHPLocal = -1;

typedef void (*fn_bplctor)(void*, void*, int, bool, void*, void*);
typedef void (*fn_bvp1)(void*, void*, void*);          // (self, arg, mi)
typedef void (*fn_bvp0)(void*, void*);                 // (self, mi)
typedef void* (*fn_bget)(int, void*);                  // static Get(int, mi)
typedef int (*fn_bi0)(void*, void*);                   // (self, mi) -> int
typedef bool (*fn_bb0)(void*, void*);
typedef uint8_t (*fn_bu80)(void*, void*);
typedef void* (*fn_btry)(void*, void*, void*);          // DiContainer.TryResolve(self, Type, mi)
typedef void (*fn_bspawn)(void*, void*, V3, Quat, void*);   // SpawnInstancesService.Spawn(self, IPlayerApi, Vector3, Quaternion, mi)
typedef void* (*fn_bpsget)(void*, int, void*);          // PlayersService.Get(self, int, mi)                  // (self, mi) -> bool
typedef void (*fn_bfire)(void*, void*, void*, uint8_t, void*);

static void* (*bots_rtinvoke)(void*, void*, void**, void**) = nullptr;     // il2cpp_runtime_invoke: ловит исключения игры
static void (*bots_fmtexc)(void*, char*, int) = nullptr;                    // il2cpp_format_exception
static const char* g_botStageLast = nullptr;

// Записывает название шага в bots.guard. Если игра упадёт, при следующем запуске на экране будет видно, на каком шаге.
static void bots_stage(const char* s) {
    g_botStageLast = s;                                  // только запоминаем в памяти; файл bots.guard пишет обработчик сигнала и только при настоящем вылете
    g_botGuardArmed = true;                              // признак "бот сейчас в работе" (файл при обычном выходе из игры не создаётся)
}
// При настоящем вылете (SIGSEGV и др.) пишем в bots.guard шаг и адрес сбоя: файл+смещение, чтобы найти функцию в dump.cs по RVA.
// Сам обработчик сигналов и цепочка к Unity - в main.cpp (rco_sig_handler); сюда он вызывает только эту запись.
static void bots_crash_log(int sig, siginfo_t* si, void* ctx) {
    if (g_botGuardArmed && !g_botGuard.empty()) {
        char buf[300]; const char* stage = g_botStageLast ? g_botStageLast : "?";
        uintptr_t pc = 0;
#if defined(__arm__)
        if (ctx) pc = ((ucontext_t*)ctx)->uc_mcontext.arm_pc;
#elif defined(__aarch64__)
        if (ctx) pc = ((ucontext_t*)ctx)->uc_mcontext.pc;
#endif
        Dl_info di; memset(&di, 0, sizeof di);
        const char* lib = "?"; uintptr_t off = 0;
        if (pc && dladdr((void*)pc, &di) && di.dli_fname) { const char* sl = strrchr(di.dli_fname, '/'); lib = sl ? sl + 1 : di.dli_fname; off = pc - (uintptr_t)di.dli_fbase; }
        int n = snprintf(buf, sizeof buf, "%s | SIG%d %s+0x%lX adr=%p", stage, sig, lib, (unsigned long)off, si ? si->si_addr : nullptr);
        int fd = open(g_botGuard.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) { if (n > 0) { ssize_t w = write(fd, buf, (size_t)n); (void)w; } close(fd); }
    }
}
static void bots_install_sig() { g_crashLogger = bots_crash_log; rco_install_sig(); }

// Вызов метода игры с перехватом исключения. ok=false и причина в g_botWhy, если игра бросила исключение.
static void* bots_call(void* mi, void* obj, void** args, bool* ok = nullptr) {
    if (ok) *ok = false;
    if (!bots_rtinvoke || !mi) { g_botWhy = "нет il2cpp_runtime_invoke"; return nullptr; }
    void* exc = nullptr;
    void* r = bots_rtinvoke(mi, obj, args, &exc);
    if (exc) {
        char buf[700] = {0};
        if (bots_fmtexc) bots_fmtexc(exc, buf, sizeof buf - 1); else strcpy(buf, "(текст недоступен)");
        std::string m(buf); for (auto& ch : m) if (ch == '\n' || ch == '\r') ch = ' ';
        g_botWhy = "исключение игры: " + m.substr(0, 140);
        blog("бот: %s", m.c_str());
        return nullptr;
    }
    if (ok) *ok = true;
    return r;
}

static std::string bstr(void* s) { return s ? str_ascii(s) : std::string(); }

// ---------------------------------------------------------------- вспомогательное
static bool bots_local_eye(V3* out) {
    void* cam = mi_CamMain ? ((fn_stat0)fptr(mi_CamMain))(mi_CamMain) : nullptr;
    if (!cam || !mi_CompTransform || !mi_TrPos) return false;
    void* tr = ((fn_getPhoton)fptr(mi_CompTransform))(cam, mi_CompTransform);
    if (!tr) return false;
    *out = ((fn_getV3)fptr(mi_TrPos))(tr, mi_TrPos);
    return true;
}
// true, если между точками нет препятствий (концы чуть укорочены, чтобы не цеплять коллайдеры самих игроков)
static bool bots_clear(V3 a, V3 b) {
    if (!mi_Linecast) return true;
    float dx = b.x - a.x, dy = b.y - a.y, dz = b.z - a.z, d = sqrtf(dx * dx + dy * dy + dz * dz);
    if (d < 2.f) return true;
    float k0 = 0.8f / d, k1 = 1.f - 0.8f / d;
    V3 p0{a.x + dx * k0, a.y + dy * k0, a.z + dz * k0}, p1{a.x + dx * k1, a.y + dy * k1, a.z + dz * k1};
    return !((fn_linecast)fptr(mi_Linecast))(p0, p1, mi_Linecast);
}

static float bots_rnd() { static unsigned s = 987654321u; s = s * 1664525u + 1013904223u; return (float)(s >> 8) / 16777216.f; }

// ---- физика (Physics.Raycast из мода: слои "всё, кроме IgnoreRaycast", триггеры игнорируем) ----
static bool bots_ray(V3 o, V3 d, float maxD, V3* hp) {
    if (!mi_Ray6) return false;
    alignas(8) char hit[128]; memset(hit, 0, sizeof hit);
    bool ok = ((fn_ray6)fptr(mi_Ray6))(o, d, hit, maxD, -5, 1, mi_Ray6);
    if (ok && hp) { const float* f = (const float*)hit; *hp = V3{f[0], f[1], f[2]}; }          // RaycastHit.point
    return ok;
}
static bool bots_ground(float x, float y0, float z, float maxDown, float* gy) {            // высота земли под точкой (луч сверху вниз)
    V3 p; if (!bots_ray(V3{x, y0, z}, V3{0.f, -1.f, 0.f}, maxDown, &p)) return false;
    *gy = p.y; return true;
}
// Есть ли препятствие впереди бота. Лучи начинаются за пределами собственного тела и идут выше высоты шага (низкие блоки - это ступени).
// mode 0: два луча по центру; 1: ширина тела (3 луча в стороны x 2 высоты) - для движения; 2: 3 луча на одной высоте - для планировщика.
static bool bots_wall(V3 pos, float dx, float dz, float len, int mode = 0) {
    if (!mi_Ray6) return false;
    const float hs[2] = {BOT_STEP_UP + 0.3f, BOT_STEP_UP + 0.8f};
    const float lat[3] = {0.f, 0.3f, -0.3f};
    int nh = (mode == 2) ? 1 : 2, nl = (mode == 0) ? 1 : 3;
    for (int i = 0; i < nh; i++) for (int j = 0; j < nl; j++) {
        V3 o{pos.x + dx * 0.5f - dz * lat[j], pos.y + hs[i], pos.z + dz * 0.5f + dx * lat[j]};
        if (bots_ray(o, V3{dx, 0.f, dz}, len, nullptr)) return true;
    }
    return false;
}
// Коридор шириной ~0.6 м от a к b выше высоты шага свободен? (для срезания углов на пути)
static bool bots_path_clear(V3 a, V3 b) {
    if (!mi_Ray6) return true;
    float dx = b.x - a.x, dz = b.z - a.z, d = sqrtf(dx * dx + dz * dz);
    if (d < 0.9f) return true;
    float ux = dx / d, uz = dz / d; const float lat[3] = {0.f, 0.3f, -0.3f};
    for (int j = 0; j < 3; j++) {
        V3 o{a.x + ux * 0.5f - uz * lat[j], a.y + BOT_STEP_UP + 0.3f, a.z + uz * 0.5f + ux * lat[j]};
        if (bots_ray(o, V3{ux, 0.f, uz}, d - 0.5f, nullptr)) return false;
    }
    return true;
}
// видимость: луч от a к b; "чисто", если он упёрся не раньше, чем за 1 м до цели (там тело игрока)
static bool bots_los(V3 a, V3 b) {
    if (!mi_Ray6) return bots_clear(a, b);
    float dx = b.x - a.x, dy = b.y - a.y, dz = b.z - a.z, d = sqrtf(dx * dx + dy * dy + dz * dz);
    if (d < 1.f) return true;
    V3 p; if (!bots_ray(a, V3{dx / d, dy / d, dz / d}, d, &p)) return true;
    float hx = p.x - a.x, hy = p.y - a.y, hz = p.z - a.z;
    return sqrtf(hx * hx + hy * hy + hz * hz) >= d - 1.0f;
}
// подходящее место рядом с игроком: земля на нужной высоте и открытая линия до вас
static bool bots_pick_spot(V3 feet, V3 eye, int seed, V3* out) {
    for (int k = 0; k < 18; k++) {
        float ang = (float)k * 0.62f + (float)seed * 1.7f, d = 10.f + (float)(k % 4) * 4.f;
        float x = feet.x + cosf(ang) * d, z = feet.z + sinf(ang) * d, gy;
        if (!bots_ground(x, eye.y + 1.f, z, 9.f, &gy)) continue;
        if (gy - feet.y > 1.5f || feet.y - gy > 2.5f) continue;
        if (!bots_los(V3{x, gy + BOT_EYE, z}, eye)) continue;
        *out = V3{x, gy, z}; return true;
    }
    return false;
}
// место, куда игрок не смотрит и которого не видит (12-24 м): сюда переносим бота как крайнюю меру, чтобы он не "появлялся из воздуха" перед вами
static bool bots_pick_hidden(V3 feet, V3 eye, int seed, V3* out) {
    for (int k = 0; k < 24; k++) {
        float ang = (float)k * 0.55f + (float)seed * 1.1f, d = 12.f + (float)(k % 4) * 4.f, gy;
        float x = feet.x + cosf(ang) * d, z = feet.z + sinf(ang) * d;
        if (!bots_ground(x, eye.y + 1.f, z, 9.f, &gy)) continue;
        if (gy - feet.y > 1.5f || feet.y - gy > 2.5f) continue;
        if (bots_los(V3{x, gy + BOT_EYE, z}, eye)) continue;                  // игрок бы его увидел
        *out = V3{x, gy, z}; return true;
    }
    return false;
}
// случайная свободная точка около center (для "обыска" места, где вас видели в последний раз)
static bool bots_random_spot(V3 center, float radius, int seed, V3* out) {
    for (int k = 0; k < 12; k++) {
        float ang = (float)k * 0.63f + (float)seed * 1.3f + bots_rnd() * 2.f, r = 2.f + radius * bots_rnd(), gy;
        float x = center.x + cosf(ang) * r, z = center.z + sinf(ang) * r;
        if (!bots_ground(x, center.y + BOT_STEP_UP + 0.6f, z, 8.f, &gy)) continue;
        if (fabsf(gy - center.y) > 2.f) continue;
        *out = V3{x, gy, z}; return true;
    }
    return false;
}
// ---- исследование карты: сетка 16x16 с временем последнего посещения + выбор следующего места поиска по карте высот мини-карты ----
static double g_botVisit[256]; static void* g_botVisitCam = nullptr;
static int bots_cov_cell(float x, float z) {
    if (g_mm.state != 3 || g_mm.span <= 1.f) return -1;
    int cx = (int)((x - g_mm.minX) / g_mm.span * 16.f), cz = (int)((z - g_mm.minZ) / g_mm.span * 16.f);
    if (cx < 0 || cz < 0 || cx > 15 || cz > 15) return -1;
    return cz * 16 + cx;
}
static void bots_mark_visit(V3 p, double now) {
    if (g_botVisitCam != g_mm.cam0) { memset(g_botVisit, 0, sizeof g_botVisit); g_botVisitCam = g_mm.cam0; }   // новая карта - забываем
    float st = g_mm.span / 16.f;
    for (int dz = -1; dz <= 1; dz++) for (int dx = -1; dx <= 1; dx++) { int c = bots_cov_cell(p.x + dx * st * 0.6f, p.z + dz * st * 0.6f); if (c >= 0) g_botVisit[c] = now; }
}
// Следующее место поиска: чем дольше здесь не были и чем ближе, тем лучше; плюс случайность, чтобы не ходить по одному маршруту.
static bool bots_pick_explore(V3 from, double now, int seed, V3* out) {
    if (g_mm.state != 3) return bots_random_spot(from, 30.f, seed, out);
    float bestScore = -1e9f; bool found = false;
    for (int k = 0; k < 28; k++) {
        int i = (int)(bots_rnd() * (float)(MM_N * MM_N)) % (MM_N * MM_N);
        float h = g_mm.h[i];
        if (isnan(h)) continue;
        float x = g_mm.minX + ((float)(i % MM_N) + 0.5f) / (float)MM_N * g_mm.span, z = g_mm.minZ + ((float)(i / MM_N) + 0.5f) / (float)MM_N * g_mm.span;
        float dx = x - from.x, dz = z - from.z, d = sqrtf(dx * dx + dz * dz);
        if (d < 12.f || fabsf(h - from.y) > 8.f) continue;
        int c = bots_cov_cell(x, z);
        float age = c >= 0 ? (float)fminf(120.0, now - g_botVisit[c]) : 60.f;
        float score = age + bots_rnd() * 25.f - 0.5f * d;
        if (score > bestScore) { bestScore = score; *out = V3{x, h, z}; found = true; }
    }
    return found;
}
// укрытие: ближайшая точка рядом с from, которую игрок не видит
static bool bots_find_cover(V3 from, V3 eye, int seed, V3* out) {
    float best = 1e9f; bool found = false;
    for (int k = 0; k < 20; k++) {
        float ang = (float)k * 0.314f + (float)seed * 0.7f, r = 4.f + (float)(k % 4) * 2.f, gy;
        float x = from.x + cosf(ang) * r, z = from.z + sinf(ang) * r;
        if (!bots_ground(x, from.y + BOT_STEP_UP + 0.6f, z, 8.f, &gy)) continue;
        if (fabsf(gy - from.y) > 1.5f) continue;
        if (bots_los(V3{x, gy + BOT_EYE, z}, eye)) continue;                                  // игрок видит эту точку - не укрытие
        if (r < best) { best = r; *out = V3{x, gy, z}; found = true; }
    }
    return found;
}
static void* bots_room() { return mi_PNRoom ? ((fn_stat0)fptr(mi_PNRoom))(mi_PNRoom) : nullptr; }
static int bots_local_actor() {
    void* lp = mi_PNLocal ? ((fn_stat0)fptr(mi_PNLocal))(mi_PNLocal) : nullptr;
    return (lp && mi_PlActor) ? ((fn_geti)fptr(mi_PlActor))(lp, mi_PlActor) : -1;
}
// Чтение Photon Hashtable (это Dictionary<object,object>) прямо из памяти: без вызовов методов игры.
// Раскладка: поле entries - массив записей {int hashCode; int next; object key; object value}.
static void* g_botStrCls = nullptr;
static std::string bots_objstr(void* o) {
    if (!o) return "";
    if (*(void**)o == g_botStrCls) return str_ascii(o);
    return "?";
}
static std::vector<std::pair<std::string, std::string>> bots_ht_pairs(void* ht) {
    std::vector<std::pair<std::string, std::string>> out;
    if (!ht || !kHashtable || !g_botStrCls) return out;
    int offE = field_off(kHashtable, "entries"), offC = field_off(kHashtable, "count");
    if (offE < 0 || offC < 0) return out;
    char* arr = *(char**)((char*)ht + offE);
    int count = *(int*)((char*)ht + offC);
    if (!arr || count <= 0 || count > 4096) return out;
    size_t len = *(size_t*)(arr + 3 * sizeof(void*));
    const size_t dataOff = 4 * sizeof(void*), esz = 8 + 2 * sizeof(void*);
    for (int i = 0; i < count && (size_t)i < len; i++) {
        char* e = arr + dataOff + (size_t)i * esz;
        int next = *(int*)(e + 4);
        void* key = *(void**)(e + 8);
        void* val = *(void**)(e + 8 + sizeof(void*));
        if (!key || next < -1) continue;                    // пустая/удалённая запись
        out.push_back({bots_objstr(key), bots_objstr(val)});
    }
    return out;
}
static std::string bots_clip(const std::string& s, size_t from, size_t n) {
    std::string o;
    for (size_t i = from; i < s.size() && o.size() < n; i++) o += (s[i] >= 32 && s[i] < 127) ? s[i] : '?';
    return o;
}
static std::vector<std::string> bots_room_teams() {
    std::vector<std::string> out;
    void* room = bots_room();
    if (!room || !mi_BRoomProps) return out;
    auto pr = bots_ht_pairs(((fn_getPhoton)fptr(mi_BRoomProps))(room, mi_BRoomProps));
    std::string keys;
    for (auto& kv : pr) {
        keys += kv.first + " ";
        if (kv.first.compare(0, 3, "td.") != 0) continue;
        size_t e = kv.first.find('.', 3);
        std::string id = kv.first.substr(3, e == std::string::npos ? std::string::npos : e - 3);
        if (!id.empty() && std::find(out.begin(), out.end(), id) == out.end()) out.push_back(id);
    }
    if (LOG_SCREEN) { g_botDbg2 = "room(" + std::to_string(pr.size()) + "): " + bots_clip(keys, 0, 100); g_botDbg3 = bots_clip(keys, 100, 110); }
    return out;
}
static std::string bots_local_team() {
    void* lp = mi_PNLocal ? ((fn_stat0)fptr(mi_PNLocal))(mi_PNLocal) : nullptr;
    if (!lp || !mi_BPlProps) return "";
    for (auto& kv : bots_ht_pairs(((fn_getPhoton)fptr(mi_BPlProps))(lp, mi_BPlProps))) if (kv.first == "team") return kv.second;
    return "";
}
static bool bots_local_alive() {
    int a = bots_local_actor();
    if (a < 0 || !mi_BSOHGet) return false;
    void* soh = ((fn_bget)fptr(mi_BSOHGet))(a, mi_BSOHGet);
    if (!soh) return false;
    return !(mi_BSOHDead && ((fn_bb0)fptr(mi_BSOHDead))(soh, mi_BSOHDead));
}

// ---------------------------------------------------------------- создание / удаление
static void bots_guard_disarm() {                    // бот убран штатно (пока жив другой бот - защита остаётся)
    for (int i = 0; i < BOT_SLOTS; i++) if (g_botSlots[i].active && i != g_slot) return;
    g_botGuardArmed = false; g_botStageLast = nullptr;
}
static void bot_fail(double now, const char* why);
static void nav_reset();
// Запасной поиск: все SpawnObjectHandler в сцене (Object.FindObjectsOfType); совпадение по владельцу или по номеру игрока.
static void* bots_find_soh_unity(void* papi, int actor, int* total) {
    static void* kUO = find_class("UnityEngine.CoreModule", "UnityEngine", "Object");
    static void* mFind = kUO ? find_method(kUO, "FindObjectsOfType", 1, 0, "System.Type") : nullptr;
    static void* kPH = find_class("Assembly-CSharp", "", "PlayerHandler");
    static int offHandler = field_off(kBSOH, "m_PlayerHandler"), offPid = field_off(kPH, "<PlayerId>k__BackingField");
    if (total) *total = -1;
    if (!mFind || !kBSOH) return nullptr;
    void* a[1] = {type_obj(kBSOH)};
    void* arr = bots_call(mFind, nullptr, a);
    if (!arr) return nullptr;
    size_t n = *(size_t*)((char*)arr + 3 * sizeof(void*));
    void** data = (void**)((char*)arr + 4 * sizeof(void*));
    if (total) *total = (int)n;
    for (size_t i = 0; i < n && i < 512; i++) {
        char* s = (char*)data[i];
        if (!s) continue;
        if (off_BSOHPlayer >= 0 && papi && *(void**)(s + off_BSOHPlayer) == papi) return s;
        void* ph = offHandler >= 0 ? *(void**)(s + offHandler) : nullptr;
        if (ph && offPid >= 0 && *(int*)((char*)ph + offPid) == actor) return s;
    }
    return nullptr;
}
// Аватар бота ищем в SpawnObjectHandler.Cache по владельцу (поле Player == PlayerApi бота): ключ в кэше может не совпадать с номером Photon.
static void* bots_find_soh_by_player(void* papi, std::string* info) {
    static void* fsg = dlsym(dlopen("libil2cpp.so", RTLD_NOW | RTLD_NOLOAD), "il2cpp_field_static_get_value");
    void* fld = kBSOH ? il2cpp_class_get_field_from_name(kBSOH, "Cache") : nullptr;
    if (!fld || !fsg || !papi || off_BSOHPlayer < 0) return nullptr;
    void* dict = nullptr; ((void (*)(void*, void*))fsg)(fld, &dict);
    if (!dict) { if (info) *info = "Cache=null"; return nullptr; }
    void* dk = *(void**)dict;
    int offE = field_off(dk, "entries"), offC = field_off(dk, "count");
    if (offE < 0 || offC < 0) { if (info) *info = "Cache: нет полей"; return nullptr; }
    char* arr = *(char**)((char*)dict + offE); int count = *(int*)((char*)dict + offC);
    if (!arr || count <= 0 || count > 4096) { if (info) *info = "Cache пуст"; return nullptr; }
    size_t len = *(size_t*)(arr + 3 * sizeof(void*));
    const size_t dataOff = 4 * sizeof(void*), esz = 12 + sizeof(void*);        // {hashCode,next,key(int), value(ptr)}
    std::string keys; void* found = nullptr;
    for (int i = 0; i < count && (size_t)i < len; i++) {
        char* e = arr + dataOff + (size_t)i * esz;
        int next = *(int*)(e + 4), key = *(int*)(e + 8); void* val = *(void**)(e + 12);
        if (!val || next < -1) continue;
        keys += std::to_string(key) + " ";
        if (*(void**)((char*)val + off_BSOHPlayer) == papi) found = val;
    }
    if (info) *info = "Cache: " + keys;
    return found;
}
static void bot_forget() {                       // состояние сбрасываем, игре ничего не сообщаем (она сама чистит игроков при выходе из комнаты)
    if (g_bot.gc && il2cpp_gchandle_free) il2cpp_gchandle_free(g_bot.gc);
    g_bot = BotState();
    nav_reset();
    bots_guard_disarm();
}
static void bot_remove() {
    if (g_bot.ctx && g_bot.spawned) {                                   // сначала убираем аватар бота из мира
        void* md = find_method(*(void**)g_bot.ctx, "Despawn", 0);
        if (md) { bots_stage("remove: PlayerSpawnContext.Despawn"); bots_call(md, g_bot.ctx, nullptr); }
    }
    if (g_bot.handlerAdded && g_bot.player && mi_BPCDisc && mi_BPCInst) {      // handler создавали вручную - так же вручную убираем
        void* pc = ((fn_stat0)fptr(mi_BPCInst))(mi_BPCInst);
        if (pc) { bots_stage("remove: PlayersController.OnPhotonPlayerDisconnected"); void* a[1] = {g_bot.player}; bots_call(mi_BPCDisc, pc, a); }
    }
    if (g_bot.player && g_punCB && mi_BPunLeft) { bots_stage("remove: OnPlayerLeftRoom"); void* a[1] = {g_bot.player}; bots_call(mi_BPunLeft, g_punCB, a); }
    blog("бот %d убран", g_bot.actor);
    bot_forget();
}
static bool bot_create(double now) {                 // создаёт бота в текущем слоте: слот 0 - враг, слот 1 - союзник
    std::string mine = bots_local_team();
    std::vector<std::string> teams = bots_room_teams();
    std::string team;
    const bool ally = (g_slot == 1);
    if (ally) team = mine;                           // союзник - в вашей команде
    else for (auto& t : teams) if (t != mine) { team = t; break; }
    if (team.empty()) { g_botDbg = ally ? "боты: не знаю вашу команду" : "боты: нет вражеской команды"; return false; }
    int actor = BOT_ACTOR_BASE + (++g_botSeq);
    void* ht = il2cpp_object_new(kHashtable);
    ((fn_ctor)fptr(mi_HtCtor))(ht, mi_HtCtor);
    ((fn_htset)fptr(mi_HtSet))(ht, S("team"), S(team.c_str()), mi_HtSet);
    bots_stage("create: Player.ctor");
    void* pl = il2cpp_object_new(kBPlayer);
    char nick[32]; snprintf(nick, sizeof nick, ally ? "Ally_%d" : "Bot_%d", g_botSeq);
    { int act = actor; bool loc = false; void* a[4] = {S(nick), &act, &loc, ht}; bool ok; bots_call(mi_BPlCtor4, pl, a, &ok); if (!ok) { g_botFails++; g_botNextSpawnT = now + 15.0; return false; } }
    if (mi_BPlSetUid) { char uid[40]; snprintf(uid, sizeof uid, "bot-%d", actor); void* a[1] = {S(uid)}; bots_call(mi_BPlSetUid, pl, a); }
    g_bot = BotState();
    g_bot.active = true; g_bot.actor = actor; g_bot.player = pl; g_bot.isAlly = ally; g_bot.team = team;
    g_bot.gc = il2cpp_gchandle_new(pl, 0);
    g_bot.bornT = now; g_bot.phase = (float)(g_botSeq % 7);
    blog("бот %d: вход в комнату (команда %s, моя %s)", actor, team.c_str(), mine.c_str());
    bots_stage("create: OnPlayerEnteredRoom");
    { void* a[1] = {pl}; bool ok; bots_call(mi_BPunEnter, g_punCB, a, &ok); if (!ok) { bot_fail(now, g_botWhy.c_str()); return false; } }
    return true;
}

// ---------------------------------------------------------------- движение и стрельба
static void bot_write(V3 p, float yawDeg, V3 vel) {
    if (!g_bot.sync) return;
    char* sb = (char*)g_bot.sync;
    if (off_BSyncPos >= 0) memcpy(sb + off_BSyncPos, &p, 12);          // целевые поля (на случай, если событие недоступно)
    if (off_BSyncRot >= 0) { float r[2] = {0.f, yawDeg}; memcpy(sb + off_BSyncRot, r, 8); }
    if (off_BSyncVel >= 0) memcpy(sb + off_BSyncVel, &vel, 12);
    if (!mi_BSyncPos || !g_bot.ph || g_botPosBroken) return;
    struct { V3 pos; uint8_t rx, ry; uint8_t pad[2]; } pk;               // PlayerPositionPacket: Vector3 + 2 байта углов
    memset(&pk, 0, sizeof pk); pk.pos = p;
    float y = fmodf(yawDeg, 360.f); if (y < 0) y += 360.f;
    pk.rx = 0; pk.ry = (uint8_t)(y / 360.f * 255.f);
    void* a[3] = {g_bot.ph, g_bot.ph, &pk};
    bots_stage("ai: OnPosition");
    bool ok; bots_call(mi_BSyncPos, g_bot.sync, a, &ok);                 // то же, что делает пришедший по сети пакет позиции
    if (!ok) g_botPosBroken = true;
    bots_stage("ai: бой");
}

static void bot_shoot_player(V3 botEye, V3 myEye) {
    if (!kBHP || off_BHPDmg < 0 || !mi_BSOHGet || !mi_BSOHMakeHit) return;
    int la = bots_local_actor();
    void* lsoh = la >= 0 ? ((fn_bget)fptr(mi_BSOHGet))(la, mi_BSOHGet) : nullptr;
    if (!lsoh) return;
    void* pk = il2cpp_object_new(kBHP);
    if (!pk) return;
    char* b = (char*)pk;
    float dmg = BOT_DMG_MIN + (BOT_DMG_MAX - BOT_DMG_MIN) * bots_rnd();
    int wpn = off_BSyncWpn >= 0 && g_bot.sync ? *(int*)((char*)g_bot.sync + off_BSyncWpn) : 1;
    if (wpn <= 0 || wpn > 65000) wpn = 1;
    if (off_BHPPid >= 0) *(int*)(b + off_BHPPid) = g_bot.actor;
    *(float*)(b + off_BHPDmg) = dmg;
    if (off_BHPWpn >= 0) *(uint16_t*)(b + off_BHPWpn) = (uint16_t)wpn;
    if (off_BHPShoot >= 0) memcpy(b + off_BHPShoot, &botEye, 12);
    if (off_BHPHit >= 0) memcpy(b + off_BHPHit, &myEye, 12);
    if (off_BHPCol >= 0) b[off_BHPCol] = 0;
    bots_stage("ai: MakeHit по игроку");
    { void* a[1] = {pk}; bool ok; bots_call(mi_BSOHMakeHit, lsoh, a, &ok); if (!ok) g_botDbg += " | урон по игроку: исключение"; }
    bots_stage("ai: бой");
}
static bool g_botFxBroken = false;
static void bot_fire_fx(bool on) {
    if (!BOT_FIRE_FX || g_botFxBroken || !mi_BSyncFire || !g_bot.sync || !g_bot.soh) return;
    void* ph = g_bot.ph;                                   // PlayerHandler бота (sender и player одинаковы)
    if (!ph) return;
    bots_stage("ai: OnFire");
    uint8_t flag = on ? 1 : 0; void* a[3] = {ph, ph, &flag}; bool ok;
    bots_call(mi_BSyncFire, g_bot.sync, a, &ok);
    if (!ok) { g_botFxBroken = true; }                  // вспышку отключаем, остальное работает
    bots_stage("ai: бой");
}
// бот попадает в другого бота (внутренний урон: игре об этом знать не нужно)
static void bot_hit_bot(BotState* v, V3 from, double now) {
    float dmg = BOT_DMG_MIN + (BOT_DMG_MAX - BOT_DMG_MIN) * bots_rnd();
    v->hp -= dmg; v->lastHurtT = now; v->hurtBot = true; v->hurtFrom = from;
    if (v->hp <= 0.f) g_slotDead[(int)(v - g_botSlots)] = true;
}
static void* bots_resolve_svc(void* klass) {            // сервис из Zenject-контейнера (TryResolve не бросает исключение, если не найдено)
    void* pc = mi_BPCInst ? ((fn_stat0)fptr(mi_BPCInst))(mi_BPCInst) : nullptr;
    void* di = (pc && off_BPCDi >= 0) ? *(void**)((char*)pc + off_BPCDi) : nullptr;
    if (!di || !klass || !mi_BDITry) return nullptr;
    void* a[1] = {type_obj(klass)};
    return bots_call(mi_BDITry, di, a);
}
static void bot_fail(double now, const char* why) {
    g_botWhy = why; blog("бот %d: %s", g_bot.actor, why);
    bot_remove();
    g_botFails++;
    if (g_botFails >= 3) { if (g_slot == 1) { g_allyOff = true; g_botWhy += " (союзник выключен)"; } else { g_botsDisabled = true; g_botWhy += " (3 неудачи, боты выключены)"; } }
    g_botNextSpawnT = now + 15.0;
}
struct BotSpawnPoint { int x, y, z; float angle; };     // SpawnPoint: Index(3 int) + Angle
static void* bots_overload(void* klass, const char* name, int argc, const char* p0sub) {
    void* it = nullptr; void* m;
    while (klass && (m = il2cpp_class_get_methods(klass, &it))) {
        if (strcmp(il2cpp_method_get_name(m), name) || (int)il2cpp_method_get_param_count(m) != argc) continue;
        const char* tn = il2cpp_type_get_name(il2cpp_method_get_param(m, 0));
        if (tn && strstr(tn, p0sub)) return m;
    }
    return nullptr;
}
static bool bots_spawn_args_default(uint8_t* out8) {     // SpawnArgs.Default (статическое поле структуры), 7 байт bool
    memset(out8, 0, 8);
    static void* fsg = dlsym(dlopen("libil2cpp.so", RTLD_NOW | RTLD_NOLOAD), "il2cpp_field_static_get_value");
    void* k = find_class("PixelCombats.Api", "PixelCombats.Api.RoomServer.Services.Spawn", "SpawnArgs");
    void* f = k ? il2cpp_class_get_field_from_name(k, "Default") : nullptr;
    if (!f || !fsg) return false;
    ((void (*)(void*, void*))fsg)(f, out8);
    return true;
}
// ---------------------------------------------------------------- навигация: A* по клеткам 1x1 м
// Клетка проходима, если от центра соседней клетки вниз луч находит землю не слишком выше/ниже, а между центрами нет стены (лучи на двух высотах).
// Поиск идёт порциями (по несколько узлов за кадр), чтобы не тормозить телефон.
static inline long long navKey(int x, int z, float y) { int yi = (int)floorf(y + 0.5f); if (yi < -2000) yi = -2000; if (yi > 2000) yi = 2000; return ((long long)(x + 100000) << 30) | ((long long)(z + 100000) << 12) | (long long)(yi + 2048); }   // клетка + уровень: лестницы и мосты над одной колонкой различаются
static inline int navCell(float w) { return (int)floorf(w); }
static void nav_reset() {
    g_navNodes.clear(); g_navOpen = std::priority_queue<BotNavOpen>();
    g_navPlanning = false; g_navPath.clear(); g_navIdx = 0; g_navPlannedAt = 0; g_navFails = 0;
}
static void nav_start(V3 from, V3 goal, double now) {
    g_navNodes.clear(); g_navOpen = std::priority_queue<BotNavOpen>();
    int sx = navCell(from.x), sz = navCell(from.z);
    g_navGoalX = navCell(goal.x); g_navGoalZ = navCell(goal.z); g_navGoalY = goal.y;
    long long k0 = navKey(sx, sz, from.y);
    g_navNodes[k0] = BotNavNode{0.f, sx, sz, from.y, false, -1};
    g_navOpen.push(BotNavOpen{1.8f * (fabsf((float)(g_navGoalX - sx)) + fabsf((float)(g_navGoalZ - sz)) + 0.5f * fabsf(goal.y - from.y)), k0});
    g_navPlanning = true; g_navExpanded = 0; g_navPlannedAt = now; g_navPlannedGoal = goal;
}
// Возвращает 1 - путь найден (g_navPath), -1 - не удалось, 0 - ещё ищем.
static int nav_step(int budget) {
    static const int DX[4] = {1, -1, 0, 0}, DZ[4] = {0, 0, 1, -1};
    while (budget-- > 0) {
        if (g_navOpen.empty()) { g_navPlanning = false; return -1; }
        BotNavOpen top = g_navOpen.top(); g_navOpen.pop();
        auto it = g_navNodes.find(top.key);
        if (it == g_navNodes.end() || it->second.closed) continue;
        BotNavNode cur = it->second; it->second.closed = true;
        if (++g_navExpanded > 2500) { g_navPlanning = false; return -1; }
        if (abs(cur.px - g_navGoalX) <= 1 && abs(cur.pz - g_navGoalZ) <= 1 && fabsf(cur.y - g_navGoalY) < 2.6f) {   // рядом с игроком и на его уровне          // дошли до клетки рядом с игроком - собираем путь
            std::vector<V3> rev; long long k = top.key;
            for (int guard = 0; guard < 6000; guard++) {
                auto jt = g_navNodes.find(k); if (jt == g_navNodes.end()) break;
                rev.push_back(V3{jt->second.px + 0.5f, jt->second.y, jt->second.pz + 0.5f});
                if (jt->second.parent < 0) break;
                k = jt->second.parent;
            }
            std::reverse(rev.begin(), rev.end());
            g_navPath = rev; g_navIdx = 0; g_navPlanning = false;
            return 1;
        }
        for (int d = 0; d < 4; d++) {
            int nx = cur.px + DX[d], nz = cur.pz + DZ[d];
            if (bots_wall(V3{cur.px + 0.5f, cur.y, cur.pz + 0.5f}, (float)DX[d], (float)DZ[d], 0.8f, 2)) continue;   // стена выше ступени между клетками
            float gy;
            if (!bots_ground(nx + 0.5f, cur.y + BOT_STEP_UP + 0.6f, nz + 0.5f, BOT_STEP_UP + BOT_DROP_MAX + 1.f, &gy)) continue;   // пропасть
            if (gy - cur.y > BOT_STEP_UP || cur.y - gy > BOT_DROP_MAX) continue;                               // слишком высокий уступ или обрыв
            long long nk = navKey(nx, nz, gy);
            auto jt = g_navNodes.find(nk);
            if (jt != g_navNodes.end() && jt->second.closed) continue;
            float ng = cur.g + 1.f + 0.6f * fabsf(gy - cur.y);                                                 // подъём/спуск немного дороже ровного места
            if (jt != g_navNodes.end() && jt->second.g <= ng) continue;
            g_navNodes[nk] = BotNavNode{ng, nx, nz, gy, false, top.key};
            g_navOpen.push(BotNavOpen{ng + 1.8f * (fabsf((float)(g_navGoalX - nx)) + fabsf((float)(g_navGoalZ - nz)) + 0.5f * fabsf(g_navGoalY - gy)), nk});   // взвешенный A*: быстрее, путь чуть длиннее оптимального
        }
    }
    return 0;
}
// Следующая точка пути: пропускаем достигнутые и "срезаем углы", если следующая точка видна напрямую.
static bool nav_next_point(V3 pos, V3* target) {
    while (g_navIdx < g_navPath.size()) {
        float dx = g_navPath[g_navIdx].x - pos.x, dz = g_navPath[g_navIdx].z - pos.z;
        if (dx * dx + dz * dz < 0.36f) g_navIdx++; else break;
    }
    if (g_navIdx >= g_navPath.size()) return false;
    for (int look = 0; look < 4 && g_navIdx + 1 < g_navPath.size(); look++) {
        V3 w2 = g_navPath[g_navIdx + 1];
        float dx = w2.x - pos.x, dz = w2.z - pos.z;
        if (dx * dx + dz * dz > 81.f || fabsf(w2.y - pos.y) > 0.8f) break;
        if (!bots_path_clear(pos, w2)) break;
        g_navIdx++;
    }
    *target = g_navPath[g_navIdx];
    return true;
}

// У аватара бота нет PlayerHandler, поэтому события движения/стрельбы некому принимать. Достаём handler бота (или создаём штатным AddPlayerHandler) и привязываем.
static void bots_ensure_handler(double now) {
    if (g_bot.ph || !g_bot.sync) return;
    if (now - g_bot.ensureT < 0.5) return;
    g_bot.ensureT = now;
    bots_stage("ai: PlayerHandler.Get");
    int act = g_bot.actor; void* a[1] = {&act};
    void* h = mi_BPHGet ? bots_call(mi_BPHGet, nullptr, a) : nullptr;
    g_botHandlerFound = h != nullptr;
    if (!h && now - g_bot.spawnT > 3.0 && mi_BPCAdd && !g_bot.handlerAdded) {
        void* pc = mi_BPCInst ? ((fn_stat0)fptr(mi_BPCInst))(mi_BPCInst) : nullptr;
        if (pc && g_bot.player) { bots_stage("ai: AddPlayerHandler"); void* b1[1] = {g_bot.player}; h = bots_call(mi_BPCAdd, pc, b1); g_bot.handlerAdded = true; blog("бот %d: AddPlayerHandler -> %p", g_bot.actor, h); }
    }
    if (h) {
        g_bot.ph = h;
        if (mi_BSyncSetPH) { bots_stage("ai: Synchronizer.set_PlayerHandler"); void* c[1] = {h}; bots_call(mi_BSyncSetPH, g_bot.sync, c); }
        if (off_BSOHPH >= 0 && g_bot.soh && !*(void**)((char*)g_bot.soh + off_BSOHPH)) *(void**)((char*)g_bot.soh + off_BSOHPH) = h;
        blog("бот %d: PlayerHandler=%p привязан", g_bot.actor, h);
    }
    bots_stage("ai: бой");
}
static void bot_ai(double now) {
    if (now - g_bot.lastAiT < 0.05) return;
    float dt = (float)(now - g_bot.lastAiT); if (dt > 0.2f || g_bot.lastAiT == 0) dt = 0.05f;
    g_bot.lastAiT = now;
    bots_stage("ai: камера");
    V3 eye; if (!bots_local_eye(&eye)) return;
    V3 feet{eye.x, eye.y - BOT_EYE, eye.z};

    if (!g_bot.soh) {
        if (!g_bot.spawned) {                              // шаг 1: берём сервис игроков из цепочки полей, находим PlayerApi бота, просим игру его заспавнить
            if (!g_bot.ips && now - g_bot.resolveT > 0.5) {
                g_bot.resolveT = now;
                bots_stage("ai: цепочка к IPlayersService");
                int la = bots_local_actor();
                void* lsoh = (la >= 0 && mi_BSOHGet) ? ((fn_bget)fptr(mi_BSOHGet))(la, mi_BSOHGet) : nullptr;
                void* lp = lsoh ? *(void**)((char*)lsoh + off_BSOHPlayer) : nullptr;
                void* sps = lp ? *(void**)((char*)lp + off_BPApiSpawnsSvc) : nullptr;
                g_bot.sps = sps;
                g_bot.ips = sps ? *(void**)((char*)sps + off_BSPSPlayers) : nullptr;
                char m[160]; snprintf(m, sizeof m, "нет IPlayersService (мой аватар=%d игрок=%d SpawnsService=%d)", lsoh ? 1 : 0, lp ? 1 : 0, sps ? 1 : 0);
                g_botDiag = m;
                blog("бот: сервисы: %s IPS=%p", m, g_bot.ips);
            }
            if (!g_bot.ips) { if (now - g_bot.bornT > 4.0) bot_fail(now, g_botDiag.c_str()); return; }
            bots_stage("ai: PlayersService.TryGetPlayer");
            int actArg = g_bot.actor; void* papi = nullptr;
            { void* ga[2] = {&actArg, &papi}; bots_call(mi_BPSTryGet, g_bot.ips, ga); }
            bots_stage("ai: после запроса PlayerApi");
            if (!papi) { if (now - g_bot.bornT > 6.0) bot_fail(now, "игра не создала PlayerApi бота"); return; }
            if (!g_bot.teamSet) {                                  // назначаем команду: игра ставит её только по событию смены свойств, а у нашего игрока "team" задан сразу при создании
                bots_stage("ai: назначение команды");
                g_bot.teamSet = true;                              // пробуем один раз
                void* tsvc = (g_bot.sps && off_BSPSTeams >= 0) ? *(void**)((char*)g_bot.sps + off_BSPSTeams) : nullptr;     // SpawnsService.TeamsService
                void* mGet = tsvc ? find_method(*(void**)tsvc, "Get", 1) : nullptr;                                         // TeamsService.Get(string teamId)
                bool ok = false; void* tapi = nullptr;
                if (mGet && !g_bot.team.empty()) { void* ga[1] = {S(g_bot.team.c_str())}; tapi = bots_call(mGet, tsvc, ga, &ok); }
                void* mAdd = (ok && tapi) ? find_method(*(void**)tapi, "AddInternal", 1) : nullptr;                       // TeamApi.AddInternal(PlayerApi)
                bool added = false;
                if (mAdd) { void* aa[1] = {papi}; bots_call(mAdd, tapi, aa, &added); }
                void* cur = off_BPApiTeam >= 0 ? *(void**)((char*)papi + off_BPApiTeam) : nullptr;                         // PlayerApi.m_Team
                char nt[120]; snprintf(nt, sizeof nt, "команда %s: TeamsService=%d Get=%d AddInternal=%d m_Team=%d", g_bot.team.c_str(), tsvc ? 1 : 0, tapi ? 1 : 0, added ? 1 : 0, cur ? 1 : 0);
                g_bot.teamNote = nt; blog("бот %d: %s", g_bot.actor, nt);
                bots_stage("ai: ждём аватар");
            }
            void* ctx = *(void**)((char*)papi + off_BPApiSpawnsCtx);
            if (!ctx && mi_BPApiGetSpawns) { bots_stage("ai: PlayerApi.get_Spawns"); ctx = bots_call(mi_BPApiGetSpawns, papi, nullptr); }
            if (!ctx && g_bot.sps && mi_BSPSGetCtx) { bots_stage("ai: SpawnsService.GetContext"); void* ca[1] = {papi}; ctx = bots_call(mi_BSPSGetCtx, g_bot.sps, ca); }
            bots_stage("ai: контекст спавна получен");
            if (!ctx) { if (now - g_bot.bornT > 6.0) bot_fail(now, "у PlayerApi бота нет контекста спавна"); return; }
            g_bot.ctx = ctx; g_bot.papi = papi;
            void* kctx = *(void**)ctx;
            bool ok = false;
            if (g_bot.attempt == 0) {                          // попытка 1: Spawn() - игра сама выбирает точку
                void* mS = find_method(kctx, "Spawn", 0);
                if (!mS) { bot_fail(now, "у контекста спавна нет метода Spawn()"); return; }
                bots_stage("ai: Spawn()");
                bots_call(mS, ctx, nullptr, &ok);
            } else {                                           // попытки 2-3: Spawn(SpawnPoint[, SpawnArgs]) - своя точка рядом с вами
                V3 c{feet.x + 6.f, feet.y, feet.z}; bool fnd = bots_pick_spot(feet, eye, g_botSeq, &c);
                BotSpawnPoint sp{(int)floorf(c.x), (int)floorf(c.y), (int)floorf(c.z), atan2f(feet.x - c.x, feet.z - c.z) * 57.29578f};
                if (g_bot.attempt == 1) {
                    void* mS = bots_overload(kctx, "Spawn", 1, "SpawnPoint");
                    if (!mS) { bot_fail(now, "нет перегрузки Spawn(SpawnPoint)"); return; }
                    bots_stage("ai: Spawn(SpawnPoint)");
                    void* sa[1] = {&sp}; bots_call(mS, ctx, sa, &ok);
                } else {
                    void* mS = bots_overload(kctx, "Spawn", 2, "SpawnPoint");
                    if (!mS) { bot_fail(now, "нет перегрузки Spawn(SpawnPoint, SpawnArgs)"); return; }
                    uint8_t ar[8]; bots_spawn_args_default(ar);
                    bots_stage("ai: Spawn(SpawnPoint, SpawnArgs)");
                    void* sa[2] = {&sp, ar}; bots_call(mS, ctx, sa, &ok);
                }
                blog("бот %d: точка спавна (%d %d %d) попытка %d", g_bot.actor, sp.x, sp.y, sp.z, g_bot.attempt + 1);
            }
            if (!ok) { bot_fail(now, g_botWhy.c_str()); return; }
            g_bot.spawned = true; g_bot.spawnT = now;
            blog("бот %d: спавн вызван (попытка %d)", g_bot.actor, g_bot.attempt + 1);
            return;
        }
        bots_stage("ai: ждём аватар");
        std::string cinfo;
        g_bot.soh = mi_BSOHGet ? ((fn_bget)fptr(mi_BSOHGet))(g_bot.actor, mi_BSOHGet) : nullptr;   // шаг 2: ждём аватар
        if (!g_bot.soh) g_bot.soh = bots_find_soh_by_player(g_bot.papi, &cinfo);
        if (!g_bot.soh) { int tot = 0; g_bot.soh = bots_find_soh_unity(g_bot.papi, g_bot.actor, &tot); cinfo += " | SOH в сцене: " + std::to_string(tot); }
        if (g_bot.soh && off_BSOHInit >= 0 && !*(uint8_t*)((char*)g_bot.soh + off_BSOHInit)) {   // аватар найден, но игра ещё не закончила его инициализацию
            if (now - g_bot.spawnT < 10.0) { g_botAiInfo = "аватар найден, ждём инициализацию"; g_bot.soh = nullptr; return; }
        }
        if (!g_bot.soh) {
            if (now - g_bot.spawnT > 4.0) {
                if (g_bot.attempt < 2) { g_bot.attempt++; g_bot.spawned = false; blog("бот %d: аватара нет (%s), следующая попытка спавна (%d)", g_bot.actor, cinfo.c_str(), g_bot.attempt + 1); }
                else { std::string m = "аватар не найден (3 способа спавна) " + cinfo; bot_fail(now, m.substr(0, 150).c_str()); }
            }
            return;
        }
        if (off_BSync >= 0) g_bot.sync = *(void**)((char*)g_bot.soh + off_BSync);
        if (!g_bot.sync) { bot_fail(now, "у аватара нет PlayerSynchronizer"); return; }
        g_bot.ph = off_BSyncPH >= 0 ? *(void**)((char*)g_bot.sync + off_BSyncPH) : nullptr;
        if (!g_bot.ph && off_BSOHPH >= 0) g_bot.ph = *(void**)((char*)g_bot.soh + off_BSOHPH);
        blog("бот %d: PlayerHandler=%p OnPosition=%d OnFire=%d", g_bot.actor, g_bot.ph, !!mi_BSyncPos, !!mi_BSyncFire);
        bots_stage("ai: позиция после спавна");
        g_bot.pos = V3{0, 0, 0}; bool gotPos = false;                     // бот остаётся там, где его заспавнила игра: никаких телепортов
        if (mi_CompTransform && mi_TrPos) { void* tr = ((fn_getPhoton)fptr(mi_CompTransform))(g_bot.sync, mi_CompTransform); if (tr) { g_bot.pos = ((fn_getV3)fptr(mi_TrPos))(tr, mi_TrPos); gotPos = true; } }
        if (!gotPos && off_BSyncPos >= 0) memcpy(&g_bot.pos, (char*)g_bot.sync + off_BSyncPos, 12);
        g_bot.placed = true; g_bot.nextFireT = now + 1.5; g_bot.lastSeenT = now; g_bot.lastRadarT = now;
        g_botFails = 0; g_botWhy = "";
        g_botDbg = "боты: бот на карте";
        blog("бот %d: аватар готов на месте спавна (%.1f %.1f %.1f)", g_bot.actor, g_bot.pos.x, g_bot.pos.y, g_bot.pos.z);
        return;
    }

    bots_stage("ai: бой");
    bots_ensure_handler(now);

    // --- цель: игрок или другой бот. Враг видит и игрока, и союзника (берёт ближайшего видимого); союзник сражается с вражеским ботом,
    //     а пока его не видит - идёт рядом с вами (follow) ---
    const V3 pEye = eye, pFeet = feet;                          // игрок (камера)
    BotState* tbot = nullptr; bool follow = false;
    const bool pAlive = bots_local_alive();
    BotState* oth = &g_botSlots[g_slot == 0 ? 1 : 0];
    const bool othOk = (oth != &g_bot) && oth->active && oth->placed && oth->soh && oth->hp > 0.f;
    if (now - g_bot.candT > 0.15) {                             // видимость кандидатов (кэш 0.15 с на бота)
        g_bot.candT = now;
        V3 myEye{g_bot.pos.x, g_bot.pos.y + BOT_EYE, g_bot.pos.z};
        g_bot.losP = pAlive && bots_los(myEye, pEye);
        g_bot.losO = othOk && bots_los(myEye, V3{oth->pos.x, oth->pos.y + BOT_EYE, oth->pos.z});
    }
    auto visibleDist = [&](V3 tf, bool los) -> float {         // расстояние до цели, если бот её видит (дальность, поле зрения, линия), иначе -1
        float ddx = tf.x - g_bot.pos.x, ddz = tf.z - g_bot.pos.z, ddy = tf.y - g_bot.pos.y;
        float dh = sqrtf(ddx * ddx + ddz * ddz), d3 = sqrtf(dh * dh + ddy * ddy);
        float fd = fabsf(fmodf(fmodf(atan2f(ddx, ddz) * 57.29578f - g_bot.yaw, 360.f) + 540.f, 360.f) - 180.f);
        float R = g_bot.losGotSince > 0 ? BOT_SIGHT * BOT_SIGHT_TRACK : BOT_SIGHT;
        return (los && (dh < 7.f || fd < BOT_FOV_DEG) && d3 <= R) ? d3 : -1.f;
    };
    float visP = pAlive ? visibleDist(pFeet, g_bot.losP) : -1.f, visO = othOk ? visibleDist(oth->pos, g_bot.losO) : -1.f;
    if (g_bot.isAlly) { if (visO > 0.f) tbot = oth; else follow = true; }
    else if (visO > 0.f && (visP < 0.f || visO < visP)) tbot = oth;
    const bool talive = tbot ? (tbot->hp > 0.f) : pAlive;
    if (tbot) { feet = tbot->pos; eye = V3{feet.x, feet.y + BOT_EYE, feet.z}; }       // дальше "цель" = выбранная цель

    float dx = feet.x - g_bot.pos.x, dz = feet.z - g_bot.pos.z;
    float dist = sqrtf(dx * dx + dz * dz); if (dist < 0.01f) dist = 0.01f;
    float ux = dx / dist, uz = dz / dist;                  // к игроку

    // скорость цели (для разброса: по бегущему целиться труднее)
    if (tbot) { g_bot.pSpeed = sqrtf(tbot->vx * tbot->vx + tbot->vz * tbot->vz); g_bot.prevEyeT = 0; }
    else if (g_bot.prevEyeT > 0 && now - g_bot.prevEyeT > 0.02) {
        float sp = sqrtf((eye.x - g_bot.prevEye.x) * (eye.x - g_bot.prevEye.x) + (eye.z - g_bot.prevEye.z) * (eye.z - g_bot.prevEye.z)) / (float)(now - g_bot.prevEyeT);
        g_bot.pSpeed += (fminf(sp, 20.f) - g_bot.pSpeed) * 0.2f;
    }
    if (!tbot && (g_bot.prevEyeT == 0 || now - g_bot.prevEyeT > 0.02)) { g_bot.prevEye = eye; g_bot.prevEyeT = now; }

    // линия огня от внутренней позиции бота (кэш 0.15 с, чтобы не гонять лишние лучи)
    bool& losNow = g_bot.losNowC;
    losNow = tbot ? g_bot.losO : g_bot.losP;
    if (follow) losNow = false;                                  // союзнику некого "видеть": он идёт за игроком

    // поле зрения: сзади бот вас не замечает (ближе 7 м замечает всегда)
    float angToPlayer = atan2f(dx, dz) * 57.29578f;
    float fovDiff = fabsf(fmodf(fmodf(angToPlayer - g_bot.yaw, 360.f) + 540.f, 360.f) - 180.f);
    bool fovOk = dist < 7.f || fovDiff < BOT_FOV_DEG;
    float dy3 = feet.y - g_bot.pos.y, dist3 = sqrtf(dist * dist + dy3 * dy3);
    float sightR = g_bot.losGotSince > 0 ? BOT_SIGHT * BOT_SIGHT_TRACK : BOT_SIGHT;   // заметил - держит в поле зрения чуть дальше
    bool seesP = losNow && fovOk && dist3 <= sightR && !follow;
    bots_mark_visit(g_bot.pos, now);
    // догадка о вашем положении должна лежать на настоящей земле вашего уровня, иначе (стена/пустота) берём точное место
    auto guess = [&](float ox, float oz) -> V3 {
        float gy; V3 p{feet.x + ox, feet.y, feet.z + oz};
        if (mi_Ray6 && bots_ground(p.x, feet.y + BOT_STEP_UP + 0.6f, p.z, 8.f, &gy) && fabsf(gy - feet.y) < 2.f) return V3{p.x, gy, p.z};
        return feet;
    };
    // --- память: бот знает о вас только то, что видел или слышал, а не ваши точные координаты ---
    if (follow && g_bot.lastHurtT > g_bot.hurtHandledT && g_bot.hurtBot) {                  // союзника ранил вражеский бот - поворачивается к нему
        g_bot.turnYaw = atan2f(g_bot.hurtFrom.x - g_bot.pos.x, g_bot.hurtFrom.z - g_bot.pos.z) * 57.29578f; g_bot.turnUntil = now + 0.7;
    }
    if (follow) { g_bot.hasSeen = true; g_bot.lastSeen = pFeet; g_bot.lastSeenT = now; g_bot.localSearches = 0; }   // союзник всегда знает, где игрок
    else if (seesP) { g_bot.hasSeen = true; g_bot.lastSeen = feet; g_bot.lastSeenT = now; g_bot.localSearches = 0; }
    else if (g_bot.lastHurtT > g_bot.hurtHandledT) {                                   // по нему стреляли - понимает, откуда примерно
        g_bot.hasSeen = true; g_bot.lastSeenT = now; g_bot.localSearches = 0;
        g_bot.lastSeen = g_bot.hurtBot ? g_bot.hurtFrom : guess((bots_rnd() - 0.5f) * 4.f, (bots_rnd() - 0.5f) * 4.f);   // ранил бот - знает, откуда
        g_bot.turnYaw = atan2f(g_bot.lastSeen.x - g_bot.pos.x, g_bot.lastSeen.z - g_bot.pos.z) * 57.29578f;      // разворачивается лицом к стрелку и на миг замирает
        g_bot.turnUntil = now + 0.7;
    } else if (dist < 10.f && g_bot.pSpeed > 3.5f && now - g_bot.lastNoiseT > 1.0) {   // услышал бег рядом
        g_bot.hasSeen = true; g_bot.lastNoiseT = now; g_bot.lastSeenT = now; g_bot.localSearches = 0;
        g_bot.lastSeen = guess((bots_rnd() - 0.5f) * 5.f, (bots_rnd() - 0.5f) * 5.f);
        g_bot.turnYaw = atan2f(g_bot.lastSeen.x - g_bot.pos.x, g_bot.lastSeen.z - g_bot.pos.z) * 57.29578f;      // оглядывается на шум
        g_bot.turnUntil = now + 0.5;
    } else if (BOT_RADAR_PERIOD > 0.f && now - g_bot.lastSeenT > BOT_RADAR_PERIOD && now - g_bot.lastRadarT > BOT_RADAR_PERIOD) {   // редкая очень грубая подсказка
        g_bot.hasSeen = true; g_bot.lastSeenT = now; g_bot.lastRadarT = now; g_bot.localSearches = 0;
        g_bot.lastSeen = guess((bots_rnd() - 0.5f) * 2.f * BOT_RADAR_ERR, (bots_rnd() - 0.5f) * 2.f * BOT_RADAR_ERR);
    } else if (!g_bot.hasSeen) {                                                       // вообще ничего не знает: идёт исследовать карту
        V3 ex; if (bots_pick_explore(g_bot.pos, now, g_botSeq, &ex)) { g_bot.lastSeen = ex; g_bot.hasSeen = true; }
    }
    g_bot.hurtHandledT = g_bot.lastHurtT;

    // --- решения: бой / отступление / смена позиции ---
    bool hurtRecently = now - g_bot.lastHurtT < 3.0;
    if (now - g_bot.lastHurtT > 4.0 && g_bot.hp < BOT_HP) g_bot.hp = fminf(BOT_HP, g_bot.hp + 6.f * dt);      // восстанавливается, пока его не трогают
    if (g_bot.brain == 1) {
        if (now >= g_bot.retreatUntil || g_bot.hp >= 70.f) { g_bot.brain = 0; g_navPlannedAt = 0; g_navPath.clear(); g_navIdx = 0; }
    } else if (g_bot.hp < 30.f && !follow && (seesP || hurtRecently) && now > g_bot.nextRetreatT) {
        g_bot.nextRetreatT = now + 3.0;
        V3 cv; if (bots_find_cover(g_bot.pos, eye, g_botSeq + (int)now, &cv)) {
            g_bot.brain = 1; g_bot.cover = cv; g_bot.retreatUntil = now + 10.0; g_navPlannedAt = 0; g_navPath.clear(); g_navIdx = 0;
            blog("бот %d: мало HP (%d), отступает в укрытие", g_bot.actor, (int)g_bot.hp);
        }
    }
    if (g_bot.brain == 2) {
        bool done = !g_navPlanning && (g_navPath.empty() || g_navIdx >= g_navPath.size()) && now - g_bot.reposT > 1.0;
        if (done || now - g_bot.reposT > 6.0) { g_bot.brain = 0; g_navPlannedAt = 0; g_navPath.clear(); g_navIdx = 0; }
    } else if (g_bot.brain == 0 && seesP && g_bot.pSpeed < 2.5f && now > g_bot.nextReposT) {            // вы стоите на месте - бот меняет позицию (обходит, выглядывает)
        g_bot.nextReposT = now + 7.0 + 5.0 * bots_rnd();
        V3 rs; if (bots_rnd() < 0.7f && bots_pick_spot(feet, eye, g_botSeq * 7 + (int)now, &rs)) {
            g_bot.brain = 2; g_bot.reposSpot = rs; g_bot.reposT = now; g_navPlannedAt = 0; g_navPath.clear(); g_navIdx = 0;
        }
    }

    // Гистерезис "видит/не видит", чтобы мигающая видимость не дёргала бота.
    if (seesP) { g_bot.losLostSince = 0; if (g_bot.losGotSince == 0) g_bot.losGotSince = now; }
    else { g_bot.losGotSince = 0; if (g_bot.losLostSince == 0) g_bot.losLostSince = now; }
    if (!g_bot.pathMode && !seesP && g_bot.losLostSince > 0 && now - g_bot.losLostSince > 0.5) g_bot.pathMode = true;
    if (g_bot.pathMode && seesP && g_bot.losGotSince > 0 && now - g_bot.losGotSince > 0.25) g_bot.pathMode = false;

    bool huntNav = g_bot.brain == 0 && g_bot.pathMode && dist > (follow ? 14.f : 2.5f);   // союзник идёт по пути, только если отстал от игрока      // не видит - идёт туда, где вас видел/слышал, и обыскивает место
    bool nav = mi_Ray6 && (g_bot.brain != 0 || huntNav);
    V3 navGoal = g_bot.brain == 1 ? g_bot.cover : (g_bot.brain == 2 ? g_bot.reposSpot : g_bot.lastSeen);
    if (g_bot.brain == 0 && now < g_bot.detourUntil) navGoal = g_bot.detour;       // временная цель: обход, если прямого пути нет

    // куда смотреть/маневрировать: на вас - только пока бот вас видит, иначе на последнее известное место (а не на ваши настоящие координаты)
    float cdx = seesP ? dx : g_bot.lastSeen.x - g_bot.pos.x, cdz = seesP ? dz : g_bot.lastSeen.z - g_bot.pos.z;
    float cdist = sqrtf(cdx * cdx + cdz * cdz); if (cdist < 0.01f) cdist = 0.01f;
    float cux = cdx / cdist, cuz = cdz / cdist;
    float wvx = 0.f, wvz = 0.f;                           // желаемая скорость, м/с
    bool holding = false;
    if (nav) {
        bool pathEmpty = g_navPath.empty() || g_navIdx >= g_navPath.size();
        float gdx = navGoal.x - g_navPlannedGoal.x, gdz = navGoal.z - g_navPlannedGoal.z;
        if (!g_navPlanning && now - g_navPlannedAt > 0.8 && (pathEmpty || now - g_navPlannedAt > 4.0 || gdx * gdx + gdz * gdz > 36.f)) {
            float ggy;                                                                      // цель должна стоять на настоящей земле, иначе путь искать бессмысленно - берём другую
            bool goalOk = bots_ground(navGoal.x, navGoal.y + BOT_STEP_UP + 0.6f, navGoal.z, 10.f, &ggy) && fabsf(ggy - navGoal.y) < 2.6f;
            if (!goalOk && g_bot.brain == 0) { V3 ex; if (bots_pick_explore(g_bot.pos, now, g_botSeq + (int)(now * 13.f), &ex)) { g_bot.lastSeen = ex; g_bot.detourUntil = 0; navGoal = ex; } }
            nav_start(g_bot.pos, navGoal, now);
        }
        if (g_navPlanning) {
            bots_stage("ai: поиск пути");
            int r = nav_step(pathEmpty ? 30 : 14);                                          // пока пути нет - ищем быстрее
            if (r == 1) g_navFails = 0;
            else if (r == -1) {
                ++g_navFails;
                if (g_navFails == 1 && g_bot.brain == 0) { V3 ex; if (bots_pick_explore(g_bot.pos, now, g_botSeq + (int)now, &ex)) { g_bot.lastSeen = ex; g_navPlannedAt = 0; } }   // до этой точки не добраться - выбираем другое место поиска
                else if (g_navFails == 2 || g_navFails == 4) {                                                     // пути к цели нет - пробуем обойти через случайную точку рядом
                    if (g_bot.brain != 0) g_bot.brain = 0;
                    V3 dv; if (bots_random_spot(g_bot.pos, 10.f, g_botSeq + (int)now, &dv)) { g_bot.detour = dv; g_bot.detourUntil = now + 6.0; g_navPlannedAt = 0; }
                } else if (g_navFails >= 6) {                                                                       // много неудач подряд - просто выбираем совсем другое место поиска (без телепортов)
                    V3 ex; if (bots_pick_explore(g_bot.pos, now, g_botSeq + (int)(now * 9.f), &ex)) { g_bot.lastSeen = ex; g_navPlannedAt = 0; }
                    g_navFails = 0; g_bot.brain = 0;
                }
            }
            bots_stage("ai: бой");
        }
        float gx = navGoal.x - g_bot.pos.x, gz = navGoal.z - g_bot.pos.z, gdist = sqrtf(gx * gx + gz * gz);
        if (g_bot.brain == 1 && gdist < 1.5f) { holding = true; /* в укрытии: стоит, ждёт восстановления */ }
        else {
            if (huntNav && gdist < 3.f && !g_navPlanning) {                    // дошли до места, а вас нет: сначала 2 раза обыскиваем окрестности, потом идём искать в другие места карты
                V3 sp; bool okSp = false;
                if (g_bot.localSearches < 2) { okSp = bots_random_spot(g_bot.lastSeen, 9.f, g_botSeq + (int)(now * 3.f), &sp); g_bot.localSearches++; }
                if (!okSp) okSp = bots_pick_explore(g_bot.pos, now, g_botSeq + (int)(now * 5.f), &sp);
                if (okSp) { g_bot.lastSeen = sp; g_navPlannedAt = 0; }
            }
            V3 tgt;
            if (nav_next_point(g_bot.pos, &tgt)) {
                float tx = tgt.x - g_bot.pos.x, tz = tgt.z - g_bot.pos.z, tl = sqrtf(tx * tx + tz * tz);
                if (tl > 1e-3f) { wvx = tx / tl * BOT_SPEED; wvz = tz / tl * BOT_SPEED; }
            } else if (gdist > 1.5f) {                                                     // пути пока нет (ищется или не нашёлся) - идём к цели напрямую, обходя препятствия скольжением, чтобы не стоять
                wvx = gx / gdist * BOT_SPEED * 0.85f; wvz = gz / gdist * BOT_SPEED * 0.85f;
            }
        }
    } else {                                              // игрока видно: держим дистанцию и маневрируем (сторону меняем не чаще, чем раз в 0.8-2.2 с)
        if (!g_navPath.empty()) { g_navPath.clear(); g_navIdx = 0; }
        if (now >= g_bot.nextStrafeFlip) { g_bot.strafeDir = -g_bot.strafeDir; g_bot.nextStrafeFlip = now + 0.8 + 1.4 * bots_rnd(); }
        float farD = follow ? 12.f : 16.f, nearD = follow ? 5.f : 8.f;                         // союзник держится рядом с игроком
        float want = cdist > farD ? 1.f : (cdist < nearD ? -1.f : 0.f);
        wvx = (cux * want + (-cuz) * (float)g_bot.strafeDir * 0.8f) * BOT_SPEED;
        wvz = (cuz * want + ( cux) * (float)g_bot.strafeDir * 0.8f) * BOT_SPEED;
    }
    if (now < g_bot.turnUntil) { wvx *= 0.25f; wvz *= 0.25f; }            // пока разворачивается на выстрел/шум - почти стоит
    // плавный разгон/торможение: бот не разворачивается мгновенно
    float ka = fminf(1.f, 7.f * dt);
    g_bot.vx += (wvx - g_bot.vx) * ka; g_bot.vz += (wvz - g_bot.vz) * ka;
    float mx = g_bot.vx * dt, mz = g_bot.vz * dt;

    // Движение: стена по ширине тела впереди, земля чуть дальше тела. Ступень (до BOT_STEP_UP): сначала поднимаемся на её уровень, потом заходим.
    float mlen = sqrtf(mx * mx + mz * mz);
    if (mlen > 1e-4f) {
        const float cxs[3] = {mx, mx, 0.f}, czs[3] = {mz, 0.f, mz};
        bool moved = false;
        for (int k = 0; k < 3 && !moved; k++) {
            float cl = sqrtf(cxs[k] * cxs[k] + czs[k] * czs[k]); if (cl < 1e-5f) continue;
            float ux2 = cxs[k] / cl, uz2 = czs[k] / cl;
            if (bots_wall(g_bot.pos, ux2, uz2, 0.8f, 2)) continue;   // та же проверка, что у планировщика: путь не должен "упираться" в то, что планировщик счёл проходимым
            float gy = g_bot.pos.y;
            if (mi_Ray6) {
                if (!bots_ground(g_bot.pos.x + ux2 * 0.55f, g_bot.pos.y + BOT_STEP_UP + 0.6f, g_bot.pos.z + uz2 * 0.55f, BOT_STEP_UP + BOT_DROP_MAX + 1.f, &gy)) continue;
                if (gy - g_bot.pos.y > BOT_STEP_UP || g_bot.pos.y - gy > BOT_DROP_MAX) continue;
            }
            float rise = gy - g_bot.pos.y;
            if (rise > 0.3f) g_bot.pos.y += fminf(rise, 7.f * dt);                    // ступень: подпрыгиваем на уровень блока, горизонтально пока не идём
            else {
                g_bot.pos.x += cxs[k]; g_bot.pos.z += czs[k];
                float dyv = gy - g_bot.pos.y;
                g_bot.pos.y += dyv > 0.f ? fminf(dyv, 7.f * dt) : fmaxf(dyv, -12.f * dt);   // спуск быстрее подъёма, как падение
            }
            if (k == 1) g_bot.vz = 0.f; else if (k == 2) g_bot.vx = 0.f;
            moved = true;
        }
        if (moved) g_bot.stuck = 0.f;
        else {
            g_bot.vx = g_bot.vz = 0.f; g_bot.stuck += dt;
            if (!nav && now - g_bot.lastFlipT > 0.5) { g_bot.strafeDir = -g_bot.strafeDir; g_bot.lastFlipT = now; }
        }
        if (nav && g_bot.stuck > 0.8f) {                                          // уткнулись на пути - строим заново; не помогает - обходим через случайную точку
            g_bot.stuck = 0.f; g_navPlannedAt = 0; g_navPath.clear(); g_navIdx = 0; g_bot.replans++;
            if (g_bot.replans >= 3) {
                g_bot.replans = 0;
                if (g_bot.brain != 0) g_bot.brain = 0;
                else { V3 dv; if (bots_random_spot(g_bot.pos, 8.f, g_botSeq + (int)(now * 7.f), &dv)) { g_bot.detour = dv; g_bot.detourUntil = now + 5.0; } }
            }
        }
    }
    // Крайняя мера: если почти не сдвинулся 8 с, переносим бота в место, которого вы не видите (раньше он появлялся прямо перед вами).
    if (nav && !holding) {
        if (g_bot.refT == 0) { g_bot.refPos = g_bot.pos; g_bot.refT = now; }
        else if (now - g_bot.refT > 2.0) {
            float rx = g_bot.pos.x - g_bot.refPos.x, rz = g_bot.pos.z - g_bot.refPos.z;
            if (rx * rx + rz * rz < 1.f) g_bot.noProg += 2.f; else g_bot.noProg = 0.f;
            g_bot.refPos = g_bot.pos; g_bot.refT = now;
        }
        if (g_bot.noProg >= 4.f && g_bot.noProg < BOT_STUCK_RESPAWN && fmodf(g_bot.noProg, 4.f) < 2.f) {     // стоит на месте: каждые 4 с меняем цель на совсем другую
            V3 ex; if (bots_pick_explore(g_bot.pos, now, g_botSeq + (int)(now * 11.f), &ex)) { g_bot.lastSeen = ex; g_bot.detourUntil = 0; g_navPlannedAt = 0; g_navPath.clear(); g_navIdx = 0; }
        }
        if (g_bot.noProg >= BOT_STUCK_RESPAWN) {                                                              // совсем заперт: пересоздаём бота (как будто убит и заспавнился снова)
            blog("бот %d: заперт %d с, пересоздаётся", g_bot.actor, (int)g_bot.noProg);
            bot_remove(); g_botNextSpawnT = now + 1.0;
            return;
        }
    } else { g_bot.noProg = 0.f; g_bot.refT = 0; }

    // Поворот: плавно, с ограничением скорости (на пути смотрит по ходу, в бою на вас).
    float vel = sqrtf(g_bot.vx * g_bot.vx + g_bot.vz * g_bot.vz);
    bool turning = now < g_bot.turnUntil;
    float targetYaw = turning ? g_bot.turnYaw : ((nav && vel > 0.5f) ? atan2f(g_bot.vx, g_bot.vz) * 57.29578f : atan2f(cdx, cdz) * 57.29578f);
    if (!g_bot.yawInit) { g_bot.yaw = targetYaw; g_bot.yawInit = true; }
    float ydiff = fmodf(fmodf(targetYaw - g_bot.yaw, 360.f) + 540.f, 360.f) - 180.f;
    float ystep = (turning ? 540.f : (nav ? 300.f : 480.f)) * dt;
    g_bot.yaw += fmaxf(-ystep, fminf(ystep, ydiff));
    g_bot.yaw = fmodf(g_bot.yaw + 360.f, 360.f);
    bot_write(g_bot.pos, g_bot.yaw, V3{g_bot.vx, 0.f, g_bot.vz});

    // Реальная позиция модели (стреляем только если она действительно рядом, а не по внутренней координате)
    V3 real = g_bot.pos;
    if (mi_CompTransform && mi_TrPos && g_bot.sync) {
        bots_stage("ai: позиция аватара");
        void* tr = ((fn_getPhoton)fptr(mi_CompTransform))(g_bot.sync, mi_CompTransform);
        if (tr) real = ((fn_getV3)fptr(mi_TrPos))(tr, mi_TrPos);
        bots_stage("ai: бой");
    }
    float ex = real.x - g_bot.pos.x, ey = real.y - g_bot.pos.y, ez = real.z - g_bot.pos.z;
    {   double& infoT = g_bot.infoT;
        if (LOG_SCREEN && now - infoT > 0.5) { infoT = now; char m[260];
            const char* modeName = g_bot.brain == 1 ? "ОТСТУПАЕТ" : (g_bot.brain == 2 ? "ПОЗИЦИЯ" : (follow ? "ЗА ИГРОКОМ" : (tbot ? "БОЙ С БОТОМ" : (nav ? "ПОИСК" : "бой"))));
            if (g_bot.isAlly) snprintf(m, sizeof m, "СОЮЗНИК: hp=%d режим=%s видит=%d реально(%.0f %.0f %.0f)", (int)g_bot.hp, modeName, losNow ? 1 : 0, real.x, real.y, real.z);
            else snprintf(m, sizeof m, "ИИ: hp=%d маг=%d ph=%d луч=%d режим=%s путь=%d/%d узлов=%d видит=%d стоит=%dс реально(%.0f %.0f %.0f) цель(%.0f %.0f %.0f)", (int)g_bot.hp, g_bot.mag, g_bot.ph ? 1 : 0, mi_Ray6 ? 1 : 0,
                     modeName, (int)g_navIdx, (int)g_navPath.size(), g_navExpanded, losNow ? 1 : 0, (int)g_bot.noProg, real.x, real.y, real.z, g_bot.pos.x, g_bot.pos.y, g_bot.pos.z);
            g_slotInfo[g_slot] = m; } }
    bool arrived = (ex * ex + ey * ey + ez * ez) < 36.f;                 // модель не дальше 6 м от целевой точки (при ходьбе она немного отстаёт)
    float rdx = eye.x - real.x, rdz = eye.z - real.z, rdist = sqrtf(rdx * rdx + rdz * rdz);
    V3 botEye{real.x, real.y + BOT_EYE, real.z};

    // Стрельба. Видимость с "запасом" 0.4 с (тонкие препятствия не сбрасывают реакцию). Очередь 6-12 выстрелов, вспышка включена на всю очередь.
    bool seeNow = arrived && fovOk && !follow && talive && rdist <= BOT_RANGE && bots_los(botEye, eye);
    if (seeNow) g_bot.lastSeeNowT = now;
    bool canSee = seeNow || (g_bot.losSeenSince > 0 && now - g_bot.lastSeeNowT < 0.4);
    bool reloading = now < g_bot.reloadUntil;
    if (BOT_MAG > 0 && g_bot.mag <= 0 && !reloading) {                    // магазин пуст - перезаряжается
        if (g_bot.fxOn) { bot_fire_fx(false); g_bot.fxOn = false; }
        g_bot.inBurst = false; g_bot.reloadUntil = now + BOT_RELOAD; reloading = true; g_bot.mag = BOT_MAG;
    }
    if (!canSee || reloading) {
        if (g_bot.fxOn) { bot_fire_fx(false); g_bot.fxOn = false; }
        g_bot.inBurst = false;
        if (!canSee) g_bot.losSeenSince = 0;
    } else {
        if (g_bot.losSeenSince == 0) { g_bot.losSeenSince = now; g_bot.nextBurstT = now + BOT_REACTION * (0.8 + 0.6 * bots_rnd()); }
        if (!g_bot.inBurst && now >= g_bot.nextBurstT) { g_bot.inBurst = true; g_bot.burstLeft = 6 + (int)(bots_rnd() * 7.f); g_bot.nextShotT = now; }
        if (g_bot.inBurst) {
            if (!g_bot.fxOn) { bot_fire_fx(true); g_bot.fxOn = true; }       // оружие "стреляет" всю очередь (анимация, вспышка, звук)
            if (now >= g_bot.nextShotT) {
                g_bot.nextShotT = now + BOT_SHOT_GAP;
                if (BOT_MAG > 0) g_bot.mag--;
                float chance = BOT_HIT_CHANCE * (1.f - 0.6f * (rdist / BOT_RANGE)) * (1.f - fminf(0.6f, g_bot.pSpeed / 10.f));
                if (seeNow && bots_rnd() < chance) { if (tbot) bot_hit_bot(tbot, real, now); else bot_shoot_player(botEye, eye); }    // урон только если реально видит
                if (--g_bot.burstLeft <= 0 || (BOT_MAG > 0 && g_bot.mag <= 0)) {
                    g_bot.inBurst = false;
                    if (g_bot.fxOn) { bot_fire_fx(false); g_bot.fxOn = false; }
                    g_bot.nextBurstT = now + BOT_BURST_PAUSE * (0.4 + 0.6 * bots_rnd());
                }
            }
        }
    }
}

// ---------------------------------------------------------------- управление
static bool bots_any_active() { for (int i = 0; i < BOT_SLOTS; i++) if (g_botSlots[i].active) return true; return false; }
static void bots_remove_all(double now, double wait) {
    for (int i = 0; i < BOT_SLOTS; i++) { if (!g_botSlots[i].active) continue; bots_set_slot(i); bot_remove(); g_botNextSpawnT = now + wait; }
    bots_set_slot(0);
}
static void bots_manage(double now) {
    bots_set_slot(0);
    void* room = bots_room();
    if (!room) { for (int i = 0; i < BOT_SLOTS; i++) if (g_botSlots[i].active) { blog("боты: вышли из комнаты"); bots_set_slot(i); bot_forget(); } bots_set_slot(0); return; }
    int cnt = mi_BRoomCount ? (int)((fn_bu80)fptr(mi_BRoomCount))(room, mi_BRoomCount) : 99;
    bool inMatch = g_lastHudT > 0 && now - g_lastHudT < 3.0;
    bool alone = cnt <= 1;
    bool pAlive = bots_local_alive();
    if (LOG_SCREEN) {                                       // строка статуса только если включена экранная отладка
        std::vector<std::string> tm = bots_room_teams();
        const BotState& e0 = g_botSlots[0]; const BotState& a1 = g_botSlots[1];
        char d[320];
        snprintf(d, sizeof d, "боты: игроков=%d команд=%d моя=%s pun=%d жив=%d | враг=%d аватар=%d hp=%d | союзник=%d аватар=%d hp=%d", cnt, (int)tm.size(),
                 bots_local_team().c_str(), g_punCB ? 1 : 0, pAlive ? 1 : 0, e0.active ? 1 : 0, e0.soh ? 1 : 0, (int)e0.hp, a1.active ? 1 : 0, a1.soh ? 1 : 0, (int)a1.hp);
        g_botDbg = d;
        if (!g_botWhy.empty()) g_botDbg += " | " + g_botWhy;
        if (g_recovHits > 0) g_botDbg += " | сбоев Unity пережито=" + std::to_string((int)g_recovHits);   // защита RCO_SAFE сработала (игра не вылетела)
    }
    if (bots_any_active() && !pAlive) { blog("боты: вы мертвы, боты уходят"); bots_remove_all(now, 2.0); return; }
    if (bots_any_active() && (!alone || !inMatch || g_botKick)) {
        blog("боты: игроков=%d матч=%d -> боты уходят", cnt, inMatch ? 1 : 0);
        bots_remove_all(now, 2.0); g_botKick = false; return;
    }
    g_botKick = false;
    // Ждём, пока вы спокойно играете: жив, в матче, не падаете. Любая смерть/смена раунда/падение откладывают появление ботов.
    {
        V3 ey; bool haveEye = bots_local_eye(&ey);
        bool ok = inMatch && pAlive && haveEye;
        if (!ok) { g_botReadyAt = now + BOT_START_DELAY; g_botPrevY = 1e9f; }
        else {
            if (g_botPrevY < 1e8f && ey.y < g_botPrevY - 3.f) g_botReadyAt = now + BOT_START_DELAY;   // быстро теряете высоту = падаете
            if (ey.y < -5.f) g_botReadyAt = now + BOT_START_DELAY;
            g_botPrevY = ey.y;
        }
        if (!g_botSlots[0].active && now < g_botReadyAt) { char w[40]; snprintf(w, sizeof w, " | старт через %d с", (int)(g_botReadyAt - now) + 1); g_botDbg += w; }
    }
    if (!alone || !inMatch || !g_punCB || now < g_botReadyAt) return;
    if (bots_room_teams().size() < 2) { g_botDbg += " | НЕТ 2 команд"; return; }
    if (!pAlive) return;
    // создаём не больше одного бота за проход: сначала враг, затем (когда враг уже на карте) союзник
    for (int s = 0; s < BOT_SLOTS; s++) {
        bots_set_slot(s);
        if (g_bot.active) continue;
        if (s == 1) {
            if (!BOT_ALLY_ENABLED || g_allyOff) break;
            if (!(g_botSlots[0].active && g_botSlots[0].placed)) break;
        }
        if (now < g_botNextSpawnT) continue;
        bot_create(now);
        break;
    }
    bots_set_slot(0);
}
// Unity упал (SIGSEGV) прямо во время работы бота и мод вернулся назад (RCO_SAFE): забываем ботов без обращения к Unity и пробуем позже.
static int g_botFaults = 0;
static void bots_on_fault() {
    g_botFaults++;
    blog("боты: сбой Unity при работе бота (%d), боты сброшены", g_botFaults);
    for (int i = 0; i < BOT_SLOTS; i++) { bots_set_slot(i); if (g_bot.active) bot_forget(); g_botNextSpawnT = now_s() + 10.0; }
    bots_set_slot(0);
    if (g_botFaults >= 4) { g_botsDisabled = true; g_botDbg = "боты: выключены (повторные сбои Unity)"; }
}
static void bots_tick() {
    if (!BOTS_ENABLED || !g_botsOk || g_botsDisabled) return;
    double now = now_s();
    for (int i = 0; i < BOT_SLOTS; i++) {                  // убитые боты уходят и появляются заново через паузу
        bots_set_slot(i);
        if (g_botDead && g_bot.active) { g_botDead = false; blog("бот %d убит", g_bot.actor); bot_remove(); g_botNextSpawnT = now + BOT_RESPAWN_WAIT; }
    }
    if (now - g_botMgrT > 1.0) { g_botMgrT = now; if (bots_any_active()) bots_stage("tick: manage"); bots_manage(now); }
    for (int i = 0; i < BOT_SLOTS; i++) { bots_set_slot(i); if (g_bot.active) bot_ai(now); }
    if (g_botGuardArmed && !g_botGuardCleared && g_botSlots[0].active && now - g_botSlots[0].bornT > 25.0) { unlink(g_botGuard.c_str()); g_botGuardCleared = true; }
    if (LOG_SCREEN) {
        g_botAiInfo = g_slotInfo[0];
        if (g_botSlots[0].active && !g_botSlots[0].teamNote.empty()) g_botAiInfo += " | " + g_botSlots[0].teamNote;
        if (g_botSlots[1].active && !g_slotInfo[1].empty()) g_botAiInfo += " | " + g_slotInfo[1];
    }
    bots_set_slot(0);
}
// вызывается из хуков попаданий: hc - HitsController, packet - HitPacket. Игрок ранит вражеского бота; союзника не ранит (дружественный огонь не считаем).
static void bots_on_hit(void* hc, void* packet) {
    if (!hc || !packet || off_BHCAvatar < 0 || off_BHPDmg < 0 || !mi_BSOHPid) return;
    if (packet == g_botLastPacket) return;                 // этот же удар уже учтён (хуков на него три)
    void* av = *(void**)((char*)hc + off_BHCAvatar);
    if (!av) return;
    for (int i = 0; i < BOT_SLOTS; i++) {
        BotState& bt = g_botSlots[i];
        if (!bt.active || !bt.placed || bt.isAlly) continue;
        if (av != bt.soh && ((fn_bi0)fptr(mi_BSOHPid))(av, mi_BSOHPid) != bt.actor) continue;   // аватар бота: тот же объект либо тот же номер
        const char* pb = (const char*)packet;
        if (off_BHPLocal >= 0 && !pb[off_BHPLocal]) return;     // только мои выстрелы
        float dmg = *(const float*)(pb + off_BHPDmg);
        if (!(dmg >= 0.5f && dmg < 100000.f)) return;
        g_botLastPacket = packet;
        bt.hp -= dmg; bt.lastHurtT = now_s(); bt.hurtBot = false;
        if (bt.hp <= 0.f) g_slotDead[i] = true;
        return;
    }
}

// ---------------------------------------------------------------- хуки Pun (нужны, чтобы получить экземпляр PunCallbacksService)
static void (*orig_BEnter)(void*, void*, void*);
static void hook_BEnter(void* self, void* pl, void* mi) {
    g_punCB = self;
    if (pl && bots_any_active() && mi_PlActor) {            // зашёл не бот, а настоящий игрок - боты уходят
        int a = ((fn_geti)fptr(mi_PlActor))(pl, mi_PlActor); bool isBot = false;
        for (int i = 0; i < BOT_SLOTS; i++) if (g_botSlots[i].active && g_botSlots[i].actor == a) isBot = true;
        if (!isBot) g_botKick = true;
    }
    orig_BEnter(self, pl, mi);
}
static void (*orig_BLeft)(void*, void*, void*);
static void hook_BLeft(void* self, void* pl, void* mi) { g_punCB = self; orig_BLeft(self, pl, mi); }
static void (*orig_BJoined)(void*, void*);
static void hook_BJoined(void* self, void* mi) {
    g_punCB = self;
    for (int i = 0; i < BOT_SLOTS; i++) if (g_botSlots[i].active) { bots_set_slot(i); bot_forget(); }
    bots_set_slot(0);
    orig_BJoined(self, mi);
}

// ---------------------------------------------------------------- поиск методов (вызывается из resolve_all)
static void bots_resolve() {
    if (!BOTS_ENABLED) return;
    g_botGuard = g_guard; size_t q = g_botGuard.rfind("skinshop.guard");
    if (q != std::string::npos) g_botGuard.replace(q, std::string::npos, "bots.guard");
    {   void* hh = dlopen("libil2cpp.so", RTLD_NOW | RTLD_NOLOAD);
        if (hh) { *(void**)&bots_rtinvoke = dlsym(hh, "il2cpp_runtime_invoke"); *(void**)&bots_fmtexc = dlsym(hh, "il2cpp_format_exception"); }
        blog("боты: runtime_invoke=%d format_exception=%d", bots_rtinvoke != nullptr, bots_fmtexc != nullptr); }
    if (access(g_botGuard.c_str(), F_OK) == 0) {
        char st[260] = {0}; FILE* gf = fopen(g_botGuard.c_str(), "r"); if (gf) { size_t n = fread(st, 1, sizeof st - 1, gf); st[n] = 0; fclose(gf); }
        unlink(g_botGuard.c_str()); g_botsDisabled = true;
        g_botDbg = std::string("боты: выключены (прошлый запуск упал на шаге: ") + st + ")"; blog("%s", g_botDbg.c_str()); return;
    }

    kBPlayer   = find_class("PhotonRealtime", "Photon.Realtime", "Player");
    kBRoomInfo = find_class("PhotonRealtime", "Photon.Realtime", "RoomInfo");
    kBRoom     = find_class("PhotonRealtime", "Photon.Realtime", "Room");
    kBPunCB    = find_class("UnityUtils", "Scripts.Pun", "PunCallbacksService");
    if (!kBPunCB) kBPunCB = find_class("Assembly-CSharp", "Scripts.Pun", "PunCallbacksService");
    kBSOH      = find_class("Assembly-CSharp", "", "SpawnObjectHandler");
    kBSync     = find_class("Assembly-CSharp", "", "PlayerSynchronizer");
    kBHC       = find_class("Assembly-CSharp", "", "HitsController");
    kBHP       = find_class("Assembly-CSharp", "", "HitPacket");

    mi_BPlCtor4   = find_method(kBPlayer, ".ctor", 4);
    mi_BPlSetUid  = find_method(kBPlayer, "set_UserId", 1);
    mi_BPlProps   = find_method(kBPlayer, "get_CustomProperties", 0);
    g_botStrCls   = find_class("mscorlib", "System", "String");
    mi_BRoomCount = find_method(kBRoom, "get_PlayerCount", 0);   // у Room свой PlayerCount (byte); у RoomInfo всегда 0
    mi_BRoomProps = find_method(kBRoomInfo, "get_CustomProperties", 0);
    mi_BSOHGet    = find_method(kBSOH, "Get", 1, 0, "System.Int32");
    mi_BSOHMakeHit= find_method(kBSOH, "MakeHit", 1);
    mi_BSOHPid    = find_method(kBSOH, "get_PlayerId", 0);
    mi_BSOHDead   = find_method(kBSOH, "get_IsDead", 0);
    mi_BSyncFire  = find_method(kBSync, "PlayerSynchroEvents_OnFire", 3);
    mi_BSyncPos   = find_method(kBSync, "PlayerSynchroEvents_OnPosition", 3);
    off_BSyncPH   = field_off(kBSync, "m_PlayerHandler");
    kBPHc         = find_class("Assembly-CSharp", "", "PlayerHandler");
    mi_BPHGet     = find_method(kBPHc, "Get", 1, 0, "System.Int32");
    mi_BSyncSetPH = find_method(kBSync, "set_PlayerHandler", 1);
    off_BSOHInit  = field_off(kBSOH, "m_IsInitialized");
    off_BSOHPH    = field_off(kBSOH, "m_PlayerHandler");
    kBPC  = find_class("Assembly-CSharp", "", "PlayersController");
    kBDI  = find_class("Zenject", "Zenject", "DiContainer");
    kBSIS = find_class("Assembly-CSharp", "ApiImpl.RoomServer.Services.Spawn.Adapters", "SpawnInstancesService");
    kBIPS = find_class("PixelCombats.Api", "PixelCombats.Api.RoomServer.Services.Players", "IPlayersService");
    kBPS  = find_class("Assembly-CSharp", "ApiImpl.RoomServer.Services.Players", "PlayersService");
    mi_BPCInst   = find_method(kBPC, "get_Instance", 0);
    mi_BPCAdd    = find_method(kBPC, "AddPlayerHandler", 1);
    mi_BPCDisc   = find_method(kBPC, "OnPhotonPlayerDisconnected", 1);
    blog("боты: PlayersController=%p Add=%p Disc=%p PlayerHandler.Get=%p", kBPC, mi_BPCAdd, mi_BPCDisc, mi_BPHGet);
    mi_BDITry    = find_method(kBDI, "TryResolve", 1, 0, "System.Type");
    mi_BSISSpawn = find_method(kBSIS, "Spawn", 3);
    mi_BPSGet    = find_method(kBPS, "Get", 1, 0, "System.Int32");
    mi_BPSTryGet = find_method(kBPS, "TryGetPlayer", 2);
    off_BPCDi    = field_off(kBPC, "DiContainer");
    off_BSISPlayers = field_off(kBSIS, "PlayersService");
    kBPApi = find_class("Assembly-CSharp", "ApiImpl.RoomServer.Services.Players", "PlayerApi");
    kBSPS  = find_class("Assembly-CSharp", "ApiImpl.RoomServer.Services.Spawn", "SpawnsService");
    kBPSC  = find_class("Assembly-CSharp", "ApiImpl.RoomServer.Services.Spawn", "PlayerSpawnContext");
    mi_BPApiGetSpawns = find_method(kBPApi, "get_Spawns", 0);
    if (kBSPS) {                                           // GetContext(IPlayerApi): среди перегрузок берём ту, где параметр - IPlayerApi
        void* it = nullptr; void* m;
        while ((m = il2cpp_class_get_methods(kBSPS, &it))) {
            if (strcmp(il2cpp_method_get_name(m), "GetContext") || il2cpp_method_get_param_count(m) != 1) continue;
            const char* tn = il2cpp_type_get_name(il2cpp_method_get_param(m, 0));
            if (tn && strstr(tn, "IPlayerApi")) { mi_BSPSGetCtx = m; break; }
        }
    }
    off_BSOHPlayer     = field_off(kBSOH, "<Player>k__BackingField");
    off_BPApiSpawnsSvc = field_off(kBPApi, "SpawnsService");
    off_BPApiSpawnsCtx = field_off(kBPApi, "m_Spawns");
    off_BSPSPlayers    = field_off(kBSPS, "PlayersService");
    off_BSPSTeams      = field_off(kBSPS, "TeamsService");
    off_BPApiTeam      = field_off(kBPApi, "m_Team");
    mi_BPunEnter  = find_method(kBPunCB, "OnPlayerEnteredRoom", 1);
    mi_BPunLeft   = find_method(kBPunCB, "OnPlayerLeftRoom", 1);
    mi_BPunJoined = find_method(kBPunCB, "OnJoinedRoom", 0);

    off_BSync = field_off(kBSOH, "Synchronizer");
    off_BSyncPos = field_off(kBSync, "CurrentplayerPosition");
    off_BSyncRot = field_off(kBSync, "CurrentplayerRotation");
    off_BSyncVel = field_off(kBSync, "Velocity");
    off_BSyncWpn = field_off(kBSync, "m_DefaultWeaponId");
    off_BHCAvatar = field_off(kBHC, "Avatar");
    off_BHPPid = field_off(kBHP, "PlayerID");   off_BHPDmg = field_off(kBHP, "Damage");
    off_BHPWpn = field_off(kBHP, "WeaponID");   off_BHPShoot = field_off(kBHP, "ShootPoint");
    off_BHPHit = field_off(kBHP, "HitPoint");   off_BHPCol = field_off(kBHP, "ColliderID");
    off_BHPLocal = field_off(kBHP, "IsLocal");

    bool core = kBPlayer && mi_BPlCtor4 && g_botStrCls && mi_BRoomCount && mi_BRoomProps && mi_BSOHGet && mi_BSOHPid &&
                mi_BPunEnter && mi_BPunLeft && mi_BPSTryGet && off_BSOHPlayer >= 0 && off_BPApiSpawnsSvc >= 0 && off_BPApiSpawnsCtx >= 0 && off_BSPSPlayers >= 0 && off_BSync >= 0 && off_BSyncPos >= 0 && off_BSyncRot >= 0 && off_BHCAvatar >= 0 && off_BHPDmg >= 0 &&
                kHashtable && mi_HtCtor && mi_HtSet && mi_PNRoom && mi_PNLocal && mi_PlActor && mi_CamMain && mi_CompTransform && mi_TrPos;
    blog("боты: ядро=%d ctor=%d ht=%d cnt=%d props=%d soh=%d pid=%d enter=%d left=%d sync=%d/%d/%d hc=%d dmg=%d makehit=%d fire=%d linecast=%d",
         core, !!mi_BPlCtor4, !!g_botStrCls, !!mi_BRoomCount, !!mi_BRoomProps, !!mi_BSOHGet, !!mi_BSOHPid, !!mi_BPunEnter, !!mi_BPunLeft,
         off_BSync, off_BSyncPos, off_BSyncRot, off_BHCAvatar, off_BHPDmg, !!mi_BSOHMakeHit, !!mi_BSyncFire, !!mi_Linecast);
    if (!core) {
        std::string m = "боты: НЕ НАЙДЕНО:";
        auto chk = [&](bool ok, const char* n) { if (!ok) { m += " "; m += n; } };
        chk(kBPlayer, "Player"); chk(mi_BPlCtor4, "Player.ctor4"); chk(g_botStrCls, "String"); chk(mi_BRoomCount, "Room.PlayerCount");
        chk(mi_BRoomProps, "Room.Props"); chk(mi_BSOHGet, "SOH.Get"); chk(mi_BSOHPid, "SOH.PlayerId"); chk(mi_BPunEnter, "Pun.Enter"); chk(mi_BPunLeft, "Pun.Left");
        chk(mi_BPSTryGet, "PS.TryGetPlayer"); chk(kBPS, "PlayersService"); chk(off_BSOHPlayer >= 0, "off.SOH.Player"); chk(off_BPApiSpawnsSvc >= 0, "off.PlayerApi.SpawnsService"); chk(off_BPApiSpawnsCtx >= 0, "off.PlayerApi.m_Spawns"); chk(off_BSPSPlayers >= 0, "off.SpawnsService.PlayersService"); chk(off_BSync >= 0, "off.Synchronizer"); chk(off_BSyncPos >= 0, "off.Pos"); chk(off_BSyncRot >= 0, "off.Rot"); chk(off_BHCAvatar >= 0, "off.HCAvatar"); chk(off_BHPDmg >= 0, "off.Dmg");
        chk(kHashtable, "kHashtable"); chk(mi_HtCtor, "HtCtor"); chk(mi_HtSet, "HtSet"); chk(mi_PNRoom, "PN.Room"); chk(mi_PNLocal, "PN.Local"); chk(mi_PlActor, "Pl.Actor");
        chk(mi_CamMain, "Cam.main"); chk(mi_CompTransform, "Comp.transform"); chk(mi_TrPos, "Tr.pos");
        g_botDbg = m; blog("%s", m.c_str()); return;
    }

    if (mi_BPunEnter) install_hook(fptr(mi_BPunEnter), (void*)hook_BEnter, (void**)&orig_BEnter);
    if (mi_BPunLeft)  install_hook(fptr(mi_BPunLeft), (void*)hook_BLeft, (void**)&orig_BLeft);
    if (mi_BPunJoined) install_hook(fptr(mi_BPunJoined), (void*)hook_BJoined, (void**)&orig_BJoined);
    bots_install_sig();
    g_botsOk = true;
    g_botDbg = "боты: готовы";
}
