// A local match with bots. The multiplayer image is only a client, so this is a server for it: it speaks the game's own
// protocol (bots_net) on a loopback socket and runs the rules, the bots and the hits. It ticks on the game's main thread,
// so it can ask the running game where things are.
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdlib>
#include <format>
#include <map>
#include <span>
#include <memory>
#include <random>
#include <string>

#include "bots_nav.h"
#include "bots_net.h"
#include "core/log.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"
#include "xdk/hle.h"

using namespace kernel;

namespace game {
extern uint32_t g_play_buttons;  // the local player's input (controls.cpp)
extern uint32_t g_bots;          // setting: how many bots, 0 no local match
extern uint32_t g_bots_map;      // setting: 0 every map in turn, else one map, its level index + 1
}

namespace bots {
namespace {

enum GhostType : uint8_t {
    kPlayer = 0, kSoldier = 1, kTeam = 5, kCapturePoint = 6, kSpawnMarker = 7, kMissile = 9, kGrenade = 0xE, kExplosionPack = 0xF, kMenu = 0xC, kView = 0xD, kWorldRoot = 0x12, kCamera = 0x17,
    kLevelSettings = 0x13, kPossession = 0x19
};
enum CameraMode { kCameraPlayer = 3, kCameraStill = 9 };
enum MenuState { kMenuSpawn = 1, kMenuInGame = 4, kMenuRoundEnd = 0xA, kMenuTeam = 0xC, kMenuKit = 0xD };
constexpr int kSlots = 24;
constexpr uint32_t kClock = 0x461D40;
constexpr float kPlayDelay = 0.1f;

double Now() {
    static const auto start = std::chrono::steady_clock::now();
    return 10 + std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

float RF(uint32_t va) { return std::bit_cast<float>(R32(va)); }
uint8_t R8(uint32_t va) { return *static_cast<uint8_t*>(HostPtr(va)); }
void WF(uint32_t va, float v) { W32(va, std::bit_cast<uint32_t>(v)); }

// ---- the running game ------------------------------------------------------------------------------------------------

class Guest {
public:
    X86Context* ctx = nullptr;

    uint32_t Connection() const {
        uint32_t client = R32(0x458718);
        return client ? R32(client + 0x34) : 0;
    }
    uint32_t World() {
        uint32_t g = R32(0x4586EC);
        return g ? Method(g, 0) : 0;
    }
    uint32_t Method(uint32_t object, uint32_t slot, std::initializer_list<uint32_t> args = {}) {
        uint32_t ecx = ctx->ecx;
        ctx->ecx = object;
        uint32_t r = CallGuest(*ctx, R32(R32(object) + slot), args);
        ctx->ecx = ecx;
        return r;
    }
    uint32_t Scratch() {
        if (!scratch_) scratch_ = CallGuest(*ctx, 0x11B58, {0x400});
        return scratch_;
    }
    // the client's object for a ghost, its NetObject part
    uint32_t Net(uint16_t id) {
        uint32_t c = Connection();
        if (!c || !id) return 0;
        uint32_t eax = ctx->eax;
        ctx->eax = id;
        uint32_t r = CallGuest(*ctx, 0x169CCF, {c + 0x614});
        ctx->eax = eax;
        return r;
    }
    struct Hit {
        bool hit = false;
        Vec3 at, normal;
        uint32_t entity = 0;
    };
    static constexpr uint32_t kAll = 0xF, kSoldiers = 4;
    Hit Ray(const Vec3& a, const Vec3& b, uint32_t mask = kAll) {
        Hit h;
        uint32_t world = World(), s = Scratch();
        if (!world || !R32(world + 0x18)) return h;
        auto put = [](uint32_t va, const Vec3& v) { WF(va, v.x), WF(va + 4, v.y), WF(va + 8, v.z), WF(va + 12, 1); };
        put(s, a), put(s + 0x10, b);
        uint32_t ebx = ctx->ebx, esi = ctx->esi;
        ctx->ebx = s, ctx->esi = s + 0x10;
        h.hit = CallGuest(*ctx, 0x1186DE, {R32(world + 0x18), mask, 1, s + 0x20, 0}) & 0xFF;
        ctx->ebx = ebx, ctx->esi = esi;
        if (!h.hit) return h;
        h.at = {RF(s + 0x20), RF(s + 0x24), RF(s + 0x28)};
        h.normal = {RF(s + 0x30), RF(s + 0x34), RF(s + 0x38)};
        h.entity = R32(s + 0x48);
        return h;
    }
    void NewLevel() { scratch_ = 0; }  // the last level's memory may be gone
    Vec3 Ground(Vec3 p, float up = 3) {
        Hit h = Ray({p.x, p.y + up, p.z}, {p.x, p.y - 400, p.z});
        if (h.hit) p.y = h.at.y;
        return p;
    }

private:
    uint32_t scratch_ = 0;
};

// ---- the match -------------------------------------------------------------------------------------------------------

struct Body {  // a living or dying soldier
    Ghost* ghost = nullptr;
    Vec3 pos, vel;
    float yaw = 0, pitch = 0, health = 100;
    int kit = 0, pose = 0, state = 0, weapon = 0, shots = 0;
    bool reload = false, alive = true, armed = false;
    uint32_t ammo[8] = {};  // the player's, clip and reserve together, by weapon
};

struct Mind {  // what a bot is up to
    std::vector<Vec3> path;
    size_t at = 0;
    bool wants_path = false;
    int flag = -1, target = -1, shots_left = 0, clip = 30;
    Vec3 goal, seen_at;
    double flag_until = 0, next_look = 0, seen_since = 0, last_seen = -100, next_shot = 0, next_strafe = 0, reloaded = 0,
           stuck_since = 0, squeeze_until = 0, alarmed = -100, next_grenade = 0;
    float error_yaw = 0, error_pitch = 0, strafe = 0;
};

struct Player {
    Ghost* ghost = nullptr;
    int slot = 0, team = 0, kit = 0, score = 0, kills = 0, deaths = 0;
    bool bot = true, wants_spawn = false;
    std::string name;
    std::shared_ptr<Body> body;
    Mind mind;
    int spawn_flag = -1;
    double respawn = 0;
    bool Alive() const { return body && body->alive; }
};

struct Kit {
    int id = 0, team = 0;
    std::string name;
};

struct Flag {
    std::string name;
    Vec3 pos;
    int home = -1, owner = -1, attacker = -1;
    bool base = false;  // cannot be taken
    float raised = 1;  // how far up the owner's colours are; for a neutral flag, the attacker's
    Ghost *ghost = nullptr, *marker = nullptr;
};

// A map's flags, in the order team 1's base, its forward flag, the centre, team 0's forward flag, team 0's base. The
// level files have none: the original server supplied them. These are chosen from each map's landmarks, not EA's.
struct FlagSpot {
    const char* name;
    Vec3 pos;
    int owner;  // -1 neutral
    bool base;
};
struct LevelInfo {
    const char* name;
    std::vector<FlagSpot> flags;  // empty: not playable here
};
// by the game's level index
const LevelInfo kLevels[] = {
    {"Backstab", {{"US Base", {840.5f, 3.3f, 185.5f}, 1, true}, {"Trenches", {672.5f, 13.85f, 377.5f}, 1, false},
                  {"Village", {521.5f, 8.5f, 511.5f}, -1, false}, {"Camo tent", {534.5f, 12.1f, 737.5f}, 0, false},
                  {"MEC Base", {330.5f, 31.6f, 905.5f}, 0, true}}},
    {"Deadly Pass",
     {{"US Base", {90.5f, -29.44f, 521.5f}, 1, true},
      {"West Ruins", {254.5f, -26.94f, 549.5f}, 1, false},
      {"The Townhall", {512.5f, -21.88f, 500.5f}, -1, false},
      {"East Ruins", {716.5f, -22.92f, 515.5f}, 0, false},
      {"MEC Base", {949.5f, -28.99f, 509.5f}, 0, true}}},
    {"Bridge Too Far",
     {{"US Base", {250.5f, 0.97f, 572.5f}, 1, true},
      {"Western Docks", {349.5f, 0.97f, 599.5f}, 1, false},
      {"Overpass", {545.5f, 12.0f, 535.5f}, -1, false},
      {"Eastern Container Area", {857.5f, 0.97f, 595.5f}, 0, false},
      {"Chinese Base", {875.5f, 0.97f, 455.5f}, 0, true}}},
    {"Dammage",
     {{"US Base", {650.5f, 10.0f, 470.5f}, 1, true},
      {"Collapsed Tunnel", {530.5f, 6.0f, 444.5f}, 1, false},
      {"Dead End", {415.5f, 6.0f, 440.5f}, -1, false},
      {"The Bridge", {318.5f, 6.96f, 590.5f}, 0, false},
      {"Chinese Base", {226.5f, 6.92f, 694.5f}, 0, true}}},
    {"Harbor Edge",
     {{"US Base", {552.5f, -0.01f, 705.5f}, 1, true},
      {"Docks", {560.5f, -0.01f, 585.5f}, 1, false},
      {"Train Yard", {461.5f, -0.01f, 576.5f}, -1, false},
      {"Busted Bus", {463.5f, -0.01f, 485.5f}, 0, false},
      {"Chinese Base", {406.5f, 5.99f, 400.5f}, 0, true}}},
    {"Honor",
     {{"US Base", {245.5f, 30.53f, 735.5f}, 1, true},
      {"Small Village", {357.5f, 14.5f, 588.5f}, 1, false},
      {"River Bridge", {607.5f, 5.35f, 560.5f}, -1, false},
      {"Ancient Temple", {529.5f, 21.17f, 326.5f}, 0, false},
      {"Chinese Base", {679.5f, 21.46f, 190.5f}, 0, true}}},
    {"Little Big Eye",
     {{"US Base", {405.5f, 17.11f, 145.5f}, 1, true},
      {"Small Village", {272.5f, 17.14f, 312.5f}, 1, false},
      {"Crashsite Center", {440.5f, 16.25f, 615.5f}, -1, false},
      {"Donkey Farm", {704.5f, 16.64f, 808.5f}, 0, false},
      {"Chinese Base", {872.5f, 35.49f, 922.5f}, 0, true}}},
    {"Missile Crisis",
     {{"EU Base", {232.5f, 71.42f, 712.5f}, 1, true},
      {"The Gate", {403.5f, 90.68f, 596.5f}, 1, false},
      {"The Factory", {566.5f, 108.22f, 372.5f}, -1, false},
      {"The Silo", {739.5f, 128.03f, 220.5f}, 0, false},
      {"Chinese Base", {854.5f, 119.43f, 410.5f}, 0, true}}},
    {"Cold Front",
     {{"EU Base", {855.5f, 32.79f, 395.5f}, 1, true},
      {"Ruins", {510.5f, 7.19f, 360.5f}, 1, false},
      {"Vault 13", {222.5f, 24.58f, 388.5f}, -1, false},
      {"Bunker Nest", {352.5f, 21.46f, 645.5f}, 0, false},
      {"Chinese Base", {335.5f, 3.02f, 925.5f}, 0, true}}},
    {"Russian Border",
     {{"EU Base", {221.5f, -14.1f, 663.5f}, 1, true},
      {"The Factory", {399.5f, 0.08f, 547.5f}, 1, false},
      {"The Warehouse", {513.5f, 0.07f, 520.5f}, -1, false},
      {"Train Yard", {651.5f, 0.1f, 407.5f}, 0, false},
      {"Chinese Base", {794.5f, -16.7f, 391.5f}, 0, true}}},
    {"Special Op",
     {{"US Base", {471.5f, 8.33f, 555.5f}, 1, true},
      {"The Crossing", {436.5f, 23.78f, 427.5f}, 1, false},
      {"Hangar", {400.5f, 39.82f, 304.5f}, -1, false},
      {"Loading Bay", {440.5f, 39.82f, 205.5f}, 0, false},
      {"Chinese Base", {541.5f, 39.85f, 232.5f}, 0, true}}},
    {"The Black Gold",
     {{"US Base", {752.5f, 4.54f, 255.5f}, 1, true},
      {"South Valley", {750.5f, 4.51f, 150.5f}, 1, false},
      {"Valley Floor", {840.5f, 4.66f, 190.5f}, -1, false},
      {"East Slope", {922.5f, 18.73f, 216.5f}, 0, false},
      {"MEC Base", {928.5f, 15.54f, 124.5f}, 0, true}}},
    {"The Nest",
     {{"US Base", {171.5f, 26.77f, 451.5f}, 1, true},
      {"The West Bridge", {419.5f, 29.41f, 534.5f}, 1, false},
      {"Mosaic Square", {503.5f, 24.62f, 646.5f}, -1, false},
      {"The East Bridge", {599.5f, 25.81f, 544.5f}, 0, false},
      {"MEC Base", {835.5f, 30.57f, 429.5f}, 0, true}}},
};
constexpr int kLevelCount = int(std::size(kLevels));

// the map after `level`: the one the setting names, or the next playable one in turn
int NextLevel(int level) {
    int fixed = int(game::g_bots_map) - 1;
    if (fixed >= 0 && fixed < kLevelCount && !kLevels[fixed].flags.empty()) return fixed;
    for (int i = 1; i <= kLevelCount; i++) {
        int next = (level + i) % kLevelCount;
        if (!kLevels[next].flags.empty()) return next;
    }
    return 0;
}

struct Corpse {
    std::shared_ptr<Body> body;
    double gone = 0;
};

// how a kit's first weapon is used and what it does
struct Gun {
    const char* kit;
    float damage, rate, range, spread;
    int burst, clip;
};
constexpr Gun kGuns[] = {
    {"assault", 24, 10, 130, 0.010f, 5, 30},  {"engineer", 11, 1.1f, 35, 0.015f, 1, 8},
    {"sniper", 85, 0.55f, 260, 0.004f, 1, 5}, {"specops", 18, 12, 90, 0.012f, 6, 30},
    {"support", 22, 9, 130, 0.014f, 10, 100},
};

class Match {
public:
    Guest guest;
    Link link;
    Nav nav;
    uint16_t port = 0;
    bool over = false;  // the player has left
    int menu_kit = -1;  // the kit last picked in the kit menu

    bool Start() {
        static int last = -1;
        level_ = last = NextLevel(last);
        LOGI("bots: the match is on %s", kLevels[level_].name);
        link.on_connected = [this] { link.Event(9); };
        link.on_closed = [this](const std::string& why) {
            LOGI("bots: connection closed, %s", why.c_str());
            running_ = false;
        };
        link.on_control = [this](int v) { Control(v); };
        link.write_moves = [this](BitWriter& w) { WriteMoves(w); };
        nav.ray = [this](const Vec3& a, const Vec3& b, Vec3& at) {
            Guest::Hit h = guest.Ray(a, b, Guest::kAll & ~Guest::kSoldiers);
            if (!h.hit) return false;
            at = h.at;
            return true;
        };
        return link.Open(port);
    }

    void Tick(X86Context& ctx) {
        guest.ctx = &ctx;
        double now = Now();
        if (running_) {
            // Others are shown a little behind the server's time. The game measures how much; here the samples from before
            // its clock was set leave it with a time in the future, so it is given one.
            *static_cast<uint8_t*>(HostPtr(kClock + 0x80)) = 0;
            WF(kClock + 0x5C, kPlayDelay);
            if (now - last_tick_ > 0.045) {
                Play(now, float(std::min(now - last_tick_, 0.1)));
                last_tick_ = now;
            }
            Paths();
        }
        if (changing_ && link.Empty()) changing_ = false, link.Event(9);
        link.Tick(now);
    }

    void LevelLoaded() {
        if (link.up()) link.Event(2);
    }

    void Request(int what, uint32_t value) {
        if (!running_ || players_.empty()) return;
        Player& me = players_[0];
        LOGI("bots: request %X value %X", what, value);
        if (round_over_) return;
        switch (what) {
            case 0x17:  // team
                if (value < 2 && int(value) != me.team) {
                    if (me.Alive()) Kill(me, nullptr, {});
                    me.team = int(value), me.ghost->dirty |= 1;
                    Balance();
                    ChooseKit(me);
                }
                Menu(kMenuKit);
                break;
            case 0x18:  // kit
                for (const Kit& k : kits_)  // the number sent is the kit's name, hashed; the menu looked it up just before
                    if (k.id == menu_kit && k.team == me.team) me.kit = k.id;
                Menu(kMenuSpawn);
                break;
            case 0x15:  // a menu's button
                if (value == 1) Menu(menu_state_ == kMenuSpawn ? kMenuKit : kMenuTeam);
                break;
            case 0x12: {  // spawn marker
                uint32_t text = R32(value + 0x18) >= 0x10 ? R32(value + 4) : value + 4;
                std::string name = static_cast<char*>(HostPtr(text));
                for (size_t i = 0; i < flags_.size(); i++)
                    if (flags_[i].name == name && flags_[i].owner == me.team) me.spawn_flag = int(i), me.wants_spawn = true;
                break;
            }
            case 0x16:
                if (me.Alive()) Kill(me, nullptr, {});
                break;
        }
    }

    // ---- bullets

    void Bullet(uint32_t bullet, uint32_t contact) {
        if (bullet && contact && running_) ShellLands(bullet, {RF(contact), RF(contact + 4), RF(contact + 8)});
        bullet_ = bullet;
        if (contact) bullet_at_ = {RF(contact), RF(contact + 4), RF(contact + 8)};
    }
    void SoldierHit(uint32_t shooter, uint32_t soldier) {
        if (!bullet_ || !running_) return;
        Player *from = nullptr, *to = nullptr;
        for (Player& p : players_) {
            uint32_t s = SoldierOf(p);
            if (!s) continue;
            if (s == soldier) to = &p;
            if (R32(s + 0x110) == shooter) from = &p;
        }
        if (!from || !to || from == to || from->team == to->team || !to->Alive()) return;
        const Gun& gun = GunOf(*from);
        float damage = gun.damage;
        if (int slot = WeaponSlot(*from)) damage = slot == 2 ? 20.f : slot == 4 ? 100.f : 40.f;  // the pistol, a knife, a launcher's shell
        float height = bullet_at_.y - to->body->pos.y, tall = to->body->pose == 0 ? 1.8f : to->body->pose == 1 ? 1.2f : 0.5f;
        if (height > tall - 0.28f) damage *= 2;
        else if (height < tall * 0.45f) damage *= 0.7f;
        Vec3 d = to->body->pos - from->body->pos;
        if (gun.burst == 1 && gun.clip == 8) damage *= std::clamp(1.3f - d.Flat() / 40, 0.2f, 1.f);
        if (!to->bot) damage *= 0.6f;  // the player has no one to heal them
        Hurt(*to, from, damage, d * (1 / std::max(0.1f, d.Length())));
    }
    // The aim goes over the wire in steps of three degrees, too coarse to hit anything with. Here the game is told the rest.
    void ExactAim(uint32_t angles, uint32_t buffer) {
        if (!running_) return;
        for (Player& p : players_) {
            uint32_t s = p.bot && p.Alive() ? SoldierOf(p) : 0;
            if (!s) continue;
            for (uint32_t at = R32(s + 0x158); at < R32(s + 0x15C); at += 4)
                if (buffer - R32(R32(at) + 8) < 0x40) {
                    WF(angles, p.body->yaw), WF(angles + 4, p.body->pitch);
                    return;
                }
        }
    }

private:
    void Control(int v) {
        LOGI("bots: client progress %d", v);
        if (v == 1) {
            BitWriter w;
            w.U(uint32_t(level_), 8), w.Str("conquest");
            link.Event(1, w);
        } else if (v == 2) {
            Build();
        }
    }

    float Random(float a, float b) { return std::uniform_real_distribution<float>(a, b)(random_); }
    int Pick(int n) { return std::uniform_int_distribution<int>(0, n - 1)(random_); }

    // ---- objects

    Ghost* Make(GhostType type, uint32_t dirty, std::function<void(BitWriter&)> init,
                std::function<void(BitWriter&, uint32_t)> update, int templ = -1) {
        Ghost* g = link.Create(type, templ);
        g->dirty = dirty;
        g->init = std::move(init);
        g->update = std::move(update);
        return g;
    }

    // the level's kits, by their HUD folder: "us/sniper"
    void ReadKits() {
        kits_.clear();
        std::vector<std::string> sides;
        uint32_t table = R32(0x45C488);
        for (uint32_t at = R32(table + 0x28), i = 0; at < R32(table + 0x2C); at += 4, i++) {
            uint32_t desc = R32(R32(at));
            const char* text = static_cast<char*>(HostPtr(desc + 200));
            std::string path(text, strnlen(text, 32));
            size_t slash = path.find('/');
            if (slash == std::string::npos) continue;
            std::string side = path.substr(0, slash), name = path.substr(slash + 1);
            auto it = std::find(sides.begin(), sides.end(), side);
            int team = int(it - sides.begin());
            if (it == sides.end()) sides.push_back(side);
            if (team < 2) sides_[team] = side;
            kits_.push_back({int(i), team, name});
        }
    }
    void ChooseKit(Player& p) {
        std::vector<int> mine;
        for (const Kit& k : kits_)
            if (k.team == p.team) mine.push_back(k.id);
        if (!mine.empty()) p.kit = p.bot ? mine[size_t(Pick(int(mine.size())))] : mine[0];
    }
    const Gun& GunOf(const Player& p) const {
        for (const Kit& k : kits_)
            if (p.body && k.id == p.body->kit)
                for (const Gun& g : kGuns)
                    if (k.name == g.kit) return g;
        return kGuns[0];
    }

    void Build() {
        LOGI("bots: building the match");
        guest.NewLevel();
        ReadKits();
        nav.Clear();
        nav.water = RF(R32(guest.World() + 8) + 0x28);
        LOGI("bots: %u kits, water at %.1f", unsigned(kits_.size()), nav.water);
        players_.clear(), flags_.clear(), corpses_.clear(), shells_.clear(), strikes_.clear();
        round_over_ = 0, searching_ = -1, bullet_ = 0, searched_.reset();
        tickets_[0] = tickets_[1] = kTickets;
        root_ = Make(kWorldRoot, 0, [](BitWriter& w) { w.U(0, 10), w.B(false); }, nullptr);
        Make(kLevelSettings, 0, [](BitWriter& w) { w.U(0, 8); }, [](BitWriter& w, uint32_t) { w.U(0, 4); });
        for (int t = 0; t < 2; t++) {
            teams_[t] = Make(kTeam, 1, [t](BitWriter& w) { w.U(uint32_t(t), 2); }, [this, t](BitWriter& w, uint32_t m) {
                w.B(m & 1);
                if (m & 1) w.U(uint32_t(std::max(0.f, std::ceil(tickets_[t]))), 12);
            });
        }
        const std::vector<FlagSpot>& kFlags = kLevels[level_].flags;
        flags_.resize(kFlags.size());
        for (size_t i = 0; i < flags_.size(); i++) {
            Flag& f = flags_[i];
            f.name = kFlags[i].name, f.home = f.owner = kFlags[i].owner, f.base = kFlags[i].base;
            f.pos = guest.Ground(kFlags[i].pos);
            LOGI("bots: flag %s at %.1f %.2f %.1f", f.name.c_str(), f.pos.x, f.pos.y, f.pos.z);
            f.marker = Make(kSpawnMarker, 1, [&f, i](BitWriter& w) {
                w.Str(f.name);
                w.Rel(f.pos);
                w.Quat(0, 0, 0, 1, 8);
                w.Pos({f.pos.x, f.pos.y + 20, f.pos.z - 20});
                w.Str(f.name);
                w.U(0, 2), w.U(uint32_t(i), 8), w.B(false);
            }, [&f](BitWriter& w, uint32_t m) {
                w.B(m & 1);
                if (m & 1) w.U(uint32_t(f.owner), 2);
            });
            f.ghost = Make(kCapturePoint, 1, [this, &f](BitWriter& w) {
                w.Quat(0, 0, 0, 1, 8);
                w.Pos(f.pos);
                w.B(false);
                w.U(link.Ref(f.marker), 10);
            }, [&f](BitWriter& w, uint32_t m) {
                w.B(m & 1);
                if (!(m & 1)) return;
                if (f.owner >= 0) w.U(f.attacker >= 0 ? 1 : 0, 2), w.U(uint32_t(f.owner), 2);
                else w.U(f.attacker >= 0 ? 2 : 0, 2), w.U(uint32_t(f.attacker), 2);
            });
            f.ghost->ready = [this, &f](uint32_t m) { return link.Known(f.marker) ? m : 0; };
        }
        int bots = std::clamp(int(game::g_bots), 1, kSlots - 1);
        players_.resize(size_t(bots) + 1);
        for (size_t i = 0; i < players_.size(); i++) {
            Player& p = players_[i];
            p.slot = int(i), p.bot = i != 0, p.team = int(i & 1);
            p.name = p.bot ? FreeName(p.team) : "Player";
            ChooseKit(p);
            MakePlayer(p);
        }
        possession_ = Make(kPossession, 0, nullptr, [this](BitWriter& w, uint32_t m) {
            for (int i = 0; i < kSlots; i++) {
                w.B(m >> i & 1);
                if (!(m >> i & 1)) continue;
                const Player& p = players_[size_t(i)];
                w.U(link.Ref(p.ghost), 10);
                w.U(p.Alive() ? link.Ref(p.body->ghost) : 0, 10);
                if (p.Alive()) w.B(true), w.U(0, 10);
            }
        });
        possession_->ready = [this](uint32_t m) {
            for (Player& p : players_)
                if (!link.Known(p.ghost) || (p.Alive() && !InWorld(p.body->ghost))) m &= ~(1u << p.slot);
            return m;
        };
        Player& me = players_[0];
        menu_ = Make(kMenu, 1, [this, &me](BitWriter& w) { w.U(link.Ref(me.ghost), 10), w.U(0, 10), w.U(0, 10); },
                     [this](BitWriter& w, uint32_t m) {
                         w.B(m & 1);
                         if (m & 1) {
                             w.U(uint32_t(menu_state_), 5);
                             if (menu_state_ == kMenuKit) w.B(true);
                             if (menu_state_ == kMenuRoundEnd) {
                                 w.U(uint32_t(std::ceil(tickets_[0])), 32), w.U(uint32_t(std::ceil(tickets_[1])), 32);
                                 w.U(players_[0].team == winner_ ? 1 : 4, 4), w.B(false), w.U(0, 32);
                             }
                         }
                         w.U(0, 3);
                     });
        menu_->ready = [this, &me](uint32_t m) { return link.Known(me.ghost) ? m : 0; };
        // what the player sees through: a camera at the player's own seat or soldier, and one over the level for the menus
        auto camera = [this, &me](CameraMode mode, Vec3 at) {
            return Make(kCamera, mode == kCameraPlayer ? 4 : 0, [mode, at](BitWriter& w) {
                w.B(false);
                w.U(mode, 6);
                w.Quat(0, 0, 0, 1, 25);
                w.Pos(at);
                w.B(false);
                w.U(0, 3), w.U(0, 6), w.U(0, 6);
                w.U(0, 3), w.U(0, 3), w.U(0, 3);  // no key frames
                w.B(false), w.U(0, 5);
            }, [this, &me](BitWriter& w, uint32_t m) {
                w.B(false), w.B(false);
                w.B(m & 4);
                if (m & 4) w.U(link.Ref(me.ghost), 10);
            });
        };
        camera_ = camera(kCameraPlayer, flags_[2].pos);
        camera_->ready = [this](uint32_t m) { return LocalControl() ? m : 0; };
        Vec3 back = flags_[0].pos - flags_[2].pos;
        back.y = 0;
        float length = std::max(1.f, std::sqrt(back.x * back.x + back.z * back.z));
        Vec3 high = flags_[2].pos + Vec3{back.x / length * 120, 0, back.z / length * 120};
        high.y = std::max(flags_[2].pos.y, guest.Ground({high.x, 250, high.z}, 0).y) + 35;
        overview_ = camera(kCameraStill, high);
        view_ = Make(kView, 1, [this, &me](BitWriter& w) { w.U(link.Ref(me.ghost), 10); }, [this](BitWriter& w, uint32_t m) {
            w.U(0, 3);
            w.B(m & 1);
            if (m & 1) w.U(link.Ref(watching_ ? camera_ : overview_), 10);
            w.U(0, 5);
        });
        view_->ready = [this, &me](uint32_t m) {
            return link.Known(me.ghost) && link.Known(watching_ ? camera_ : overview_) && (!watching_ || LocalControl()) ? m : 0;
        };
        menu_state_ = kMenuTeam;
        watching_ = false;
        running_ = true;
        last_tick_ = Now();
    }

    void Menu(int state) {
        menu_state_ = state;
        menu_->dirty |= 1;
    }
    void Say(const std::string& text, int category = 0) {
        BitWriter w;
        w.U(uint32_t(category), 2), w.B(false), w.Str(text), w.Unorm(5.f / 7200, 16), w.Unorm(0, 8);
        link.Event(5, w);
    }

    // what the messages call a side: its kits' folder is ac, ch, us or eu
    std::string SideName(int team) const {
        const std::string& side = sides_[team];
        return side == "ac" ? "MEC" : side == "ch" ? "China" : side == "eu" ? "EU" : side == "us" ? "US" : team ? "US" : "MEC";
    }

    // a name of that side nobody has yet
    std::string FreeName(int team) {
        static const char* const kChinese[kSlots] = {
            "Wei", "Chen", "Li", "Zhang", "Wang", "Liu", "Yang", "Zhao", "Huang", "Zhou", "Wu", "Xu",
            "Sun", "Ma", "Zhu", "Hu", "Guo", "He", "Lin", "Gao", "Luo", "Zheng", "Liang", "Song"};
        static const char* const kEuropean[kSlots] = {
            "Muller", "Dubois", "Rossi", "Jansen", "Schmidt", "Moreau", "Bianchi", "Novak", "Weber", "Laurent", "Ricci",
            "Fischer", "Bakker", "Lefevre", "Costa", "Larsen", "Wagner", "Garnier", "Romano", "Kowalski", "Becker", "Visser",
            "Bernard", "Nilsson"};
        static const char* const kNames[2][kSlots] = {
            {"Rashid", "Karim", "Nasser", "Yusuf", "Hakim", "Farouk", "Samir", "Tariq", "Khalil", "Omar", "Jamal", "Hassan",
             "Mansour", "Faisal", "Walid", "Ibrahim", "Salim", "Bashir", "Anwar", "Zaid", "Idris", "Murad", "Rafiq", "Adnan"},
            {"Harris", "Miller", "Dawson", "Cooper", "Reyes", "Walker", "Brooks", "Hayes", "Foster", "Bennett", "Griffin", "Carter",
             "Sullivan", "Parker", "Morgan", "Turner", "Collins", "Ramirez", "Jenkins", "Porter", "Hughes", "Myers", "Ford", "Wallace"}};
        const char* const* names = sides_[team] == "ch" ? kChinese : sides_[team] == "eu" ? kEuropean : kNames[team];
        for (const char* name : std::span(names, kSlots))
            if (std::none_of(players_.begin(), players_.end(), [name](const Player& p) { return p.name == name; })) return name;
        return "Soldier";
    }

    void MakePlayer(Player& p) {
        p.ghost = Make(kPlayer, 15, [&p](BitWriter& w) {
            w.U(p.bot ? uint32_t(100 + p.slot) : 1, 8);  // the client knows its own player by its connection's number
            w.Str(p.name);
            w.U(uint32_t(p.slot), 5);
            w.Str("<--->"), w.U(0, 32), w.U(0, 32), w.U(0, 32), w.U(0, 32), w.U(0, 32);
        }, [&p](BitWriter& w, uint32_t m) {
            w.B(m & 1);
            if (m & 1) w.U(uint32_t(p.team), 4);
            w.B(m & 2);
            if (m & 2) w.U(uint32_t(p.score), 16);
            w.B(m & 4);
            if (m & 4) w.U(0, 5);
            w.U(0, 2);
            w.B(m & 8);
            if (m & 8) w.U(uint32_t(p.kills) & 255, 8), w.U(uint32_t(p.deaths) & 255, 8), w.U(0, 8);
            w.U(0, 3);
        });
    }

    // ---- life and death

    void Spawn(Player& p, const Vec3& at, float yaw) {
        p.body = std::make_shared<Body>();
        p.mind = {};
        p.mind.next_look = Now() + Random(0.2f, 1);
        std::shared_ptr<Body> b = p.body;
        b->pos = at, b->yaw = yaw, b->kit = p.kit;
        p.mind.clip = GunOf(p).clip;
        b->ghost = Make(kSoldier, 1 | 2 | 4 | 8, nullptr, [this, b](BitWriter& w, uint32_t m) {
            w.B(false);
            w.B(m & 1);
            if (m & 1) w.B(true), w.B(true), w.B(true);
            w.B(m & 2);
            if (m & 2) {
                int h = std::clamp(int(std::ceil(b->health)), 0, 100);
                w.U(uint32_t(h), 7);
                if (!h) w.U(0, 1), w.F32(b->vel.x), w.F32(b->vel.y), w.F32(b->vel.z);
            }
            w.B(m & 4);
            if (m & 4) WriteMovement(w, *b);
            w.B(m & 8);
            if (m & 8) w.Snorm(Turn(b->yaw) / 6.2831853f, 32), w.Snorm(b->pitch / 3.1415927f, 32);
            w.U(0, 3);
        }, p.kit);
        possession_->dirty |= 1u << p.slot;
        if (!p.bot) {
            watching_ = true;
            camera_->dirty |= 4, view_->dirty |= 1;
            Menu(kMenuInGame);
        }
    }

    void WriteMovement(BitWriter& w, const Body& b) {
        w.B(false);  // at the packet's time
        w.B(false);  // in the world
        w.U(uint32_t(b.weapon), 4);
        w.B(true), w.Pos(b.pos);
        w.Rel(b.vel);
        w.U(uint32_t(b.pose), 2), w.U(uint32_t(b.state), 3);
        w.B(false);  // ground material
        w.B(false), w.B(false);
        w.Snorm(Turn(b.yaw) / 6.2831853f, 8), w.Snorm(b.pitch / 3.1415927f, 8);  // see ExactAim
        w.B(true), w.U(uint32_t(b.shots & 63), 6), w.B(b.reload);
        w.B(false);
        w.Unorm(1, 32);
    }

    static float Turn(float a) {  // into -pi..pi
        while (a > 3.1415927f) a -= 6.2831853f;
        while (a < -3.1415927f) a += 6.2831853f;
        return a;
    }

    void Hurt(Player& p, Player* by, float damage, const Vec3& push) {
        p.body->health -= damage;
        p.body->ghost->dirty |= 2;
        if (by) {
            p.mind.alarmed = Now();
            if (p.mind.target < 0) p.mind.target = by->slot, p.mind.seen_at = by->body->pos, p.mind.seen_since = Now();
        }
        if (p.body->health <= 0) Kill(p, by, push);
    }

    void Kill(Player& p, Player* by, const Vec3& push) {
        double now = Now();
        p.body->health = 0, p.body->alive = false;
        p.body->vel = push * 250;
        p.body->ghost->dirty = 2;
        possession_->dirty |= 1u << p.slot;
        corpses_.push_back({p.body, now + 8});
        p.deaths++, p.ghost->dirty |= 8;
        p.respawn = now + (p.bot ? Random(6, 11) : 5);
        p.spawn_flag = -1;
        tickets_[p.team] -= 1, teams_[p.team]->dirty |= 1;
        if (by) {
            by->kills++, by->score += 10, by->ghost->dirty |= 2 | 8;
            if (by->mind.target == p.slot) by->mind.target = -1;
        }
        if (!p.bot) p.wants_spawn = false;
        LOGI("bots: %s killed %s, tickets %.0f %.0f", by ? by->name.c_str() : "nobody", p.name.c_str(), tickets_[0], tickets_[1]);
        if (by && (!p.bot || !by->bot)) Say(by->name + " killed " + p.name);
    }

    bool SpawnPlace(int flag, Vec3& at) {
        const Flag& f = flags_[size_t(flag)];
        for (int i = 0; i < 12; i++) {
            float a = Random(0, 6.283f), r = Random(4, 14);
            Vec3 d{r * std::sin(a), 0, r * std::cos(a)}, p = f.pos;
            bool ok = true;
            for (int k = 1; k <= 6 && ok; k++) {
                Vec3 next = f.pos + d * (float(k) / 6);
                ok = nav.Step(p, next);
                p = next;
            }
            for (const Player& o : players_)
                if (o.Alive() && (o.body->pos - p).Length() < 1.2f) ok = false;
            if (!ok) continue;
            at = p;
            return true;
        }
        at = f.pos;
        return false;
    }

    void Respawns(double now) {
        for (auto it = corpses_.begin(); it != corpses_.end();) {
            if (now < it->gone) {
                ++it;
                continue;
            }
            link.Destroy(it->body->ghost);
            it = corpses_.erase(it);
        }
        int spawned = 0;
        for (Player& p : players_) {
            if (p.Alive() || now < p.respawn || spawned >= 2 || !link.Known(p.ghost)) continue;
            if (!p.bot) {
                if (watching_ && !p.wants_spawn) {  // the moment of death is over: choose again
                    watching_ = false, view_->dirty |= 1;
                    Menu(kMenuKit);
                }
                if (!p.wants_spawn) continue;
            }
            std::vector<int> mine;
            for (size_t i = 0; i < flags_.size(); i++)
                if (flags_[i].owner == p.team) mine.push_back(int(i));
            if (mine.empty()) continue;
            if (mine.size() > 1 && Pick(4))  // mostly not all the way back at the base
                std::erase_if(mine, [this](int i) { return flags_[size_t(i)].base; });
            int flag = p.spawn_flag >= 0 && flags_[size_t(p.spawn_flag)].owner == p.team ? p.spawn_flag
                                                                                         : mine[size_t(Pick(int(mine.size())))];
            if (p.bot) ChooseKit(p);
            Vec3 at;
            SpawnPlace(flag, at);
            p.wants_spawn = false;
            Vec3 d = flags_[2].pos - at;
            Spawn(p, at, std::atan2(-d.x, d.z));
            spawned++;
        }
    }

    // ---- the client's side of things

    uint32_t SoldierOf(const Player& p) {
        uint32_t net = p.Alive() ? guest.Net(link.Ref(p.body->ghost)) : 0;
        return net ? net - 0x8C : 0;
    }
    uint32_t LocalSoldier() { return SoldierOf(players_[0]); }
    // a possession record for a soldier that is not in the world yet could be applied twice
    bool InWorld(const Ghost* soldier) {
        uint32_t net = guest.Net(link.Ref(soldier));
        return net && R8(net - 0x8C + 0x84) & 8;
    }
    // the client's own soldier: it stands still until the server has placed it once
    bool LocalControl() {
        uint32_t soldier = LocalSoldier();
        return soldier && R32(soldier + 0x110);
    }
    bool Victim(uint32_t entity) {
        for (Player& p : players_)
            if (uint32_t s = SoldierOf(p); s && entity - s < 0x300) return true;
        return false;
    }
    int WeaponSlot(const Player& p) {
        if (p.bot) return p.body->weapon;
        uint32_t s = LocalSoldier();
        return s ? int(R32(R32(s + 0x140) + 4)) : 0;
    }
    void ReadLocal(Player& me) {
        uint32_t s = LocalSoldier();
        if (!s || !(R8(s + 0xCC) & 1)) return;
        uint32_t list = R32(s + 8 + 0xAC), part = list ? R32(list) : 0;
        if (!part) return;
        uint32_t ecx = guest.ctx->ecx;
        guest.ctx->ecx = part;
        uint32_t m = CallGuest(*guest.ctx, 0x181303, {});
        guest.ctx->ecx = ecx;
        me.body->pos = {RF(m + 48), RF(m + 52), RF(m + 56)};
        if (uint32_t weapon = R32(R32(s + 0x158) + 4 * R32(R32(s + 0x140) + 4)); R32(weapon + 4))
            me.body->yaw = RF(R32(weapon + 4) + 0x10), me.body->pitch = RF(R32(weapon + 4) + 0x14);
        if (!me.body->armed) me.body->armed = Arm(s);
        else Used(me, s);
    }
    // Full magazines, by the weapons' own descriptions. The client only has those once it runs the soldier itself.
    bool Arm(uint32_t soldier) {
        uint32_t begin = R32(soldier + 0x158), end = R32(soldier + 0x15C);
        for (uint32_t at = begin; at < end; at += 4)
            if (!R32(R32(at) + 0x14)) return false;
        for (uint32_t at = begin; at < end; at += 4)
            for (uint32_t which : {0x14u, 0x18u}) {
                uint32_t sim = R32(R32(at) + which), desc = sim ? R32(sim + 8) : 0;
                if (!desc) continue;
                uint32_t clip = std::min(R32(desc + 0xC), 1000u), mags = std::clamp(R32(desc + 0x10), 1u, 20u);  // a knife: no end
                W32(sim + 0x3C, clip), W32(sim + 0x40, std::min(clip * (mags - 1), 1000u));
            }
        return true;
    }

    // ---- grenades, rockets and the like: the client only shows them, they fly here

    struct Shell {
        Ghost* ghost = nullptr;
        GhostType type{};
        Vec3 pos, vel;
        double born = 0, boom = 0, gone = 0;  // boom: when it goes off, 0 on contact
        int owner = 0;
        float damage = 0, radius = 0, gravity = 9.8f;
        bool rest = false;
    };
    double planted_ = 0;  // when the player last threw something
    double fired_ = 0, recharged_ = 0;  // the last press, when the next strike can be called
    bool firing_ = false, held_ = false;  // the trigger, and whether this press has been used up
    int slot_ = 0;
    struct Strike {
        Vec3 at;
        int owner, left, templ;
        float spread;
        double next;
    };
    const std::string& KitName(const Player& p) const {
        static const std::string none;
        for (const Kit& k : kits_)
            if (p.body && k.id == p.body->kit) return k.name;
        return none;
    }
    static Vec3 Facing(float yaw, float pitch) {
        return {-std::sin(yaw) * std::cos(pitch), std::sin(pitch), std::cos(yaw) * std::cos(pitch)};
    }
    static void Bearing(BitWriter& w, const Vec3& d) {  // turned from +z to the way it flies
        float yaw = std::atan2(d.x, d.z) / 2, pitch = -std::atan2(d.y, std::max(0.001f, d.Flat())) / 2;
        float cy = std::cos(yaw), sy = std::sin(yaw), cx = std::cos(pitch), sx = std::sin(pitch);
        w.B(cy * cx < 0), w.Snorm(cy * sx, 8), w.Snorm(sy * cx, 8), w.Snorm(-sy * sx, 8);
    }
    // which object a weapon throws: its description's projectile, found in the level's tables
    uint32_t ProjectileOf(uint32_t desc) {
        uint32_t holder = R32(desc + 0x68);
        return holder ? guest.Method(holder, 0x1C) : 0;
    }
    bool Projectile(uint32_t desc, GhostType& type, int& templ) {
        uint32_t want = ProjectileOf(desc);
        for (auto [table, t] : {std::pair{0x45C47Cu, kGrenade}, {0x45C480u, kMissile}, {0x45C478u, kExplosionPack}}) {
            uint32_t list = R32(table);
            if (!list || !want) continue;
            for (uint32_t at = R32(list + 0x28), i = 0; at < R32(list + 0x2C); at += 4, i++)
                if (R32(at) && R32(R32(at)) == want) {
                    type = t, templ = int(i);
                    return true;
                }
        }
        return false;
    }
    void Launch(GhostType type, int templ, int owner, const Vec3& pos, const Vec3& vel, float damage, float radius, double fuse) {
        auto shell = std::make_shared<Shell>();
        double now = Now();
        shell->type = type, shell->pos = pos, shell->vel = vel, shell->born = now, shell->owner = owner;
        shell->damage = damage, shell->radius = radius, shell->boom = fuse > 0 ? now + fuse : 0;
        if (type == kMissile) shell->gravity = 0;
        std::weak_ptr<Shell> weak = shell;
        auto velocity = [](BitWriter& w, const Vec3& v) { w.Snorm(v.x / 2048, 16), w.Snorm(v.y / 2048, 16), w.Snorm(v.z / 2048, 16); };
        Vec3 start = vel;
        shell->ghost = Make(type, 1, [type, start, velocity](BitWriter& w) {
            if (type == kMissile) return w.B(false);
            velocity(w, start);
            if (type == kGrenade) w.B(false);
        }, [weak, type, velocity](BitWriter& w, uint32_t m) {
            auto s = weak.lock();
            if (!s) return type == kExplosionPack ? w.U(0, 2) : w.U(0, 3);
            w.B(m & 1);
            if (type == kGrenade) {
                if (m & 1) w.Pos(s->pos), Bearing(w, s->vel);
                w.B(m & 4);
                if (m & 4) w.F32(float(Now()));  // goes off
                w.B(false);                      // a bounce's sound
            } else if (type == kMissile) {
                if (m & 1) Bearing(w, s->vel), w.Pos(s->pos), velocity(w, s->vel);
                w.B(false);
                w.B(m & 4);
                if (m & 4) w.B(false), w.U(0, 9), w.U(255, 8);
            } else {
                if (m & 1) {
                    for (float v : {s->pos.x, s->pos.y, s->pos.z}) w.Unorm((v + 512) / 2048, 16);
                    Bearing(w, Vec3{0, 0, 1}), w.B(false), w.B(false);
                }
                w.B(m & 4);
                if (m & 4) w.U(0, 9), w.F32(float(Now()));
            }
        }, templ);
        shells_.push_back(shell);
    }
    void Shells(double now, float dt) {
        for (size_t i = 0; i < shells_.size(); i++) {
            Shell& s = *shells_[i];
            if (s.gone) continue;
            if (!s.rest) {
                s.vel.y -= s.gravity * dt;
                Vec3 to = s.pos + s.vel * dt, at;
                Vec3 d = to - s.pos;
                float length = std::max(0.001f, d.Length());
                Guest::Hit h = guest.Ray(s.pos, to + d * (0.15f / length), now - s.born > 0.15 ? Guest::kAll : Guest::kAll & ~Guest::kSoldiers);
                if (h.hit) {
                    at = h.at - d * (0.2f / length);
                    if (!s.boom) {
                        s.pos = at, s.boom = now;
                    } else if (s.type == kExplosionPack) {
                        s.pos = at, s.vel = {}, s.rest = true;
                    } else {  // a bounce: off the ground, or back from a wall
                        Vec3 n = h.normal, out = s.vel - n * (2 * (s.vel.x * n.x + s.vel.y * n.y + s.vel.z * n.z));
                        s.pos = at, s.vel = out * (Victim(h.entity) ? 0.15f : 0.4f);
                        if (n.y > 0.6f && s.vel.Length() < 1.5f) s.vel = {}, s.rest = true;
                    }
                } else {
                    s.pos = to;
                }
                s.ghost->dirty |= 1;
            }
            if ((s.boom && now >= s.boom) || now - s.born > 300 || s.pos.y < nav.water - 20) {
                s.ghost->dirty |= 1 | 4;
                s.gone = now + (s.damage > 0 ? 3 : 25);  // smoke stays a while
                if (s.damage > 0) Explode(s.pos, s.radius, s.damage, s.owner);
            }
        }
        std::erase_if(shells_, [&](const std::shared_ptr<Shell>& s) {
            if (!s->gone || now < s->gone) return false;
            link.Destroy(s->ghost);
            return true;
        });
        for (Strike& s : strikes_)
            if (now > s.next && s.left > 0) {
                s.left--, s.next = now + Random(0.4f, 1);
                Vec3 at = s.at + Vec3{Random(-s.spread, s.spread), 0, Random(-s.spread, s.spread)};
                Launch(kMissile, s.templ, s.owner, at + Vec3{0, 90, -20}, Vec3{0, -90, 20}, 140, 10, 0);
            }
        std::erase_if(strikes_, [](const Strike& s) { return s.left <= 0; });
    }
    void Explode(const Vec3& at, float radius, float damage, int owner) {
        if (round_over_) return;
        Player& by = players_[size_t(owner)];
        for (Player& p : players_) {
            if (!p.Alive() || (p.team == by.team && &p != &by)) continue;
            Vec3 d = p.body->pos + Vec3{0, 0.9f, 0} - at, wall;
            float far = d.Length();
            if (far > radius) continue;
            if (far > 1 && nav.ray(at + Vec3{0, 0.4f, 0}, p.body->pos + Vec3{0, 1.2f, 0}, wall)) continue;
            float hurt = damage * std::min(1.f, 1.25f * (1 - far / radius));
            if (!p.bot) hurt *= 0.6f;
            Hurt(p, &p == &by ? nullptr : &by, hurt, (d + Vec3{0, 1, 0}) * (1 / std::max(1.f, far)));
        }
    }
    // a launcher's shell is a bullet to the client, so it flies there and only its blast is counted here
    void ShellLands(uint32_t bullet, const Vec3& at) {
        uint32_t s = players_[0].Alive() ? LocalSoldier() : 0;
        if (!s || KitName(players_[0]) != "assault" || R32(s + 0x15C) - R32(s + 0x158) < 8) return;
        uint32_t sim = R32(R32(R32(s + 0x158) + 4) + 0x14), desc = sim ? R32(sim + 8) : 0, owner = R32(bullet + 0x30);
        uint32_t what = desc ? ProjectileOf(desc) : 0;
        if (!what || !owner || R32(owner + 8) != R32(s + 0x110)) return;
        if (R32(bullet + 0x28) == what) Explode(at, 6, 100, 0);
    }
    // The player's weapons run in the client; what they throw or call for is noticed by the ammunition gone.
    void Used(Player& me, uint32_t soldier) {
        int slot = 0;
        for (uint32_t at = R32(soldier + 0x158); at < R32(soldier + 0x15C) && slot < 8; at += 4, slot++) {
            uint32_t sim = R32(R32(at) + 0x14), desc = sim ? R32(sim + 8) : 0;
            if (!desc) continue;
            uint32_t left = R32(sim + 0x3C) + R32(sim + 0x40), had = me.body->ammo[slot];
            me.body->ammo[slot] = left;
            if (left < had && slot != 0 && slot != 2) Use(me, slot, desc), planted_ = Now();
        }
        // some weapons cost the client nothing: it waits for the server, which sees the trigger here
        double now = Now();
        bool fire = game::g_play_buttons & 0x100, pressed = fire && !firing_;
        if (pressed) fired_ = now, held_ = false;
        firing_ = fire;
        uint32_t selection = R32(soldier + 0x140), weapons = R32(soldier + 0x158);
        int held = selection ? int(R32(selection + 4)) : 0;
        if (held != slot_) slot_ = held, fired_ = now, held_ = true;  // a new press for a new weapon
        const std::string& kit = KitName(me);
        if (pressed && kit == "specops" && held == 1 && now - planted_ > 0.6)  // the detonator
            for (const auto& s : shells_)
                if (s->type == kExplosionPack && !s->gone && s->owner == 0) s->boom = now;
        // the artillery radio and the laser designator: how long the trigger is held
        double hold = kit == "support" && held == 1 ? 1.5 : kit == "sniper" && held == 1 ? 1 : 0;
        if (hold == 0) return;
        uint32_t sim = R32(R32(weapons + 4 * uint32_t(held)) + 0x14), desc = sim ? R32(sim + 8) : 0;
        if (!desc) return;
        uint32_t clip = R32(sim + 0x3C), spare = R32(sim + 0x40);
        if (clip + spare == 0 && recharged_ && now > recharged_) {
            W32(sim + 0x3C, R32(desc + 0xC)), me.body->ammo[held] = R32(desc + 0xC), recharged_ = 0;
        } else if (fire && !held_ && now - fired_ > hold && clip + spare > 0) {
            if (!Use(me, held, desc)) return;  // tried again while the trigger is held
            held_ = true;
            W32(sim + (clip ? 0x3C : 0x40), (clip ? clip : spare) - 1);
            if (clip == 1 && spare) W32(sim + 0x3C, 1), W32(sim + 0x40, spare - 1);
            me.body->ammo[held] = clip + spare - 1;
            if (clip + spare == 1) recharged_ = now + 60;
        }
    }
    // false: nothing to use it on
    bool Use(Player& me, int slot, uint32_t desc) {
        const std::string& kit = KitName(me);
        Body& b = *me.body;
        Vec3 ahead = Facing(b.yaw, b.pitch), eye = Eye(b);
        GhostType type{};
        int templ = 0;
        bool thrown = Projectile(desc, type, templ);
        float speed = RF(desc + 0x48);
        if (thrown) {
            Vec3 from = eye + ahead * 0.6f;
            if (type == kMissile) Launch(type, templ, 0, from, ahead * std::max(speed, 60.f), 140, 7, 0);
            else if (type == kExplosionPack) Launch(type, templ, 0, from, ahead * speed, 160, 8, 300);
            else if (kit == "specops") Launch(type, templ, 0, from, ahead * speed + Vec3{0, 2, 0}, 30, 8, 2.5);  // stun
            else if (slot == 3 && kit != "sniper") Launch(type, templ, 0, from, ahead * speed + Vec3{0, 2, 0}, 130, 9, 3.5);
            else Launch(type, templ, 0, from, ahead * speed + Vec3{0, 2, 0}, 0, 0, 2.5);  // smoke
        } else if (slot == 1 && (kit == "support" || kit == "sniper")) {
            Vec3 at;
            if (!nav.ray(eye, eye + ahead * 1000, at)) return false;
            bool many = kit == "support";
            strikes_.push_back({at, 0, many ? 8 : 1, many ? 0 : 1, many ? 11.f : 0.5f, Now() + 2.5});
        } else if (kit == "support" && slot == 4) {  // the medkit: for the one in front, or the player
            Player* who = &me;
            for (Player& p : players_)
                if (&p != &me && p.Alive() && p.team == me.team && (p.body->pos + Vec3{0, 1, 0} - eye - ahead * 2).Length() < 2) who = &p;
            if (who->body->health >= 100) return false;
            who->body->health = std::min(100.f, who->body->health + 50), who->body->ghost->dirty |= 2;
            if (who != &me) me.score += 10, me.ghost->dirty |= 2;
        }
        return true;
    }

    bool WriteCorrection(BitWriter& w) {
        const Player& me = players_[0];
        uint32_t soldier = LocalSoldier();
        if (!soldier || R32(soldier + 0x110) == 0) return false;  // possession not applied yet
        if (R8(soldier + 0xCC) & 1) return false;
        BitWriter p;  // the ammunition follows in Arm
        p.Rel(me.body->pos), p.Rel(me.body->pos);
        p.U(0, 3);
        p.B(false), p.B(false), p.F31(0), p.B(false);
        p.B(true), p.B(true), p.U(0, 4), p.U(0, 1), p.U(0, 1), p.B(false);
        uint32_t begin = R32(soldier + 0x158), end = R32(soldier + 0x15C);
        for (uint32_t at = begin; at < end; at += 4) {
            uint32_t weapon = R32(at);
            p.B(true), p.B(false);
            p.B(true), p.B(false), p.U(1, 16);
            p.B(true), p.B(false), p.U(0, 16);
            if (R32(weapon + 0xC)) p.B(false);
        }
        w.B(true), w.B(true), w.B(false);
        w.B(true), w.U(link.Ref(me.body->ghost), 10), w.U(0, 4), w.U(link.Ref(root_), 10);
        w.U(p.size(), 16);
        w.Append(p);
        LOGI("bots: placed the player at %.1f %.1f %.1f", me.body->pos.x, me.body->pos.y, me.body->pos.z);
        return true;
    }
    void WriteMoves(BitWriter& w) {
        uint32_t c = guest.Connection();
        if (!c || !running_) return;
        uint32_t moves = c + 0x6CC;
        w.U(R32(moves + 0x28), 14);  // everything sent so far is processed
        if (R8(moves + 0x44)) {      // asks for the baseline slots: none
            w.B(true), w.B(true), w.B(true), w.B(false);
            return;
        }
        double now = Now();
        if (players_[0].Alive() && link.Known(players_[0].body->ghost) && now > next_correction_) {
            next_correction_ = now + 0.3;
            if (WriteCorrection(w)) return;
        }
        w.B(false);
    }

    // ---- rules

    void Flags(float dt) {
        int held[2] = {};
        for (Flag& f : flags_) {
            int near[2] = {};
            for (const Player& p : players_)
                if (p.Alive() && (p.body->pos - f.pos).Flat() < kFlagRadius && std::fabs(p.body->pos.y - f.pos.y) < 8) near[p.team]++;
            if (f.owner >= 0) held[f.owner]++;
            if (f.base) continue;
            int lead = near[0] == near[1] ? -1 : near[0] > near[1] ? 0 : 1, owner = f.owner, attacker = f.attacker;
            float step = dt * float(std::min(3, std::abs(near[0] - near[1]))) / 9;
            if (f.owner >= 0) {
                if (lead >= 0 && lead != f.owner) {
                    f.attacker = lead, f.raised -= step;
                    if (f.raised <= 0) f.owner = -1, f.raised = 0;
                } else if (lead == f.owner || !near[f.owner ^ 1]) {
                    f.raised = std::min(1.f, f.raised + std::max(step, dt / 15));
                    if (f.raised >= 1) f.attacker = -1;
                }
            } else if (lead >= 0) {
                if (f.attacker != lead) {
                    if ((f.raised -= step) <= 0) f.attacker = lead, f.raised = 0;
                } else if ((f.raised += step) >= 1) {
                    f.owner = lead, f.attacker = -1, f.raised = 1;
                    for (Player& p : players_)
                        if (p.Alive() && p.team == lead && (p.body->pos - f.pos).Flat() < kFlagRadius) p.score += 20, p.ghost->dirty |= 2;
                }
            }
            if (owner == f.owner && attacker == f.attacker) continue;
            f.ghost->dirty |= 1;
            if (owner != f.owner) {
                f.marker->dirty |= 1;
                LOGI("bots: %s now belongs to %d", f.name.c_str(), f.owner);
                if (f.owner >= 0) Say(SideName(f.owner) + " captured " + f.name);
            }
        }
        // the side with fewer flags bleeds
        if (held[0] != held[1]) {
            int loser = held[0] < held[1] ? 0 : 1;
            float before = std::ceil(tickets_[loser]);
            tickets_[loser] -= dt * float(std::abs(held[0] - held[1])) * 0.12f;
            if (std::ceil(tickets_[loser]) != before) teams_[loser]->dirty |= 1;
        }
        for (int t = 0; t < 2; t++)
            if (tickets_[t] <= 0 && !round_over_) {
                tickets_[t] = 0, winner_ = t ^ 1;
                round_over_ = Now() + 15;
                LOGI("bots: round over, team %d wins", winner_);
                Menu(kMenuRoundEnd);
            }
    }

    // To another map: the client is sent back to its clock sync, which leaves its level, then loaded as on joining
    // (Control). Its objects go first, so the next level's start from nothing.
    void ChangeLevel(int next) {
        LOGI("bots: next map %s", kLevels[next].name);
        level_ = next;
        running_ = false, changing_ = true;
        link.DestroyAll();
        players_.clear(), flags_.clear(), corpses_.clear(), shells_.clear(), strikes_.clear();
        root_ = possession_ = menu_ = camera_ = overview_ = view_ = nullptr, teams_[0] = teams_[1] = nullptr;
    }

    void NextRound() {
        LOGI("bots: next round");
        round_over_ = 0;
        for (int t = 0; t < 2; t++) tickets_[t] = kTickets, teams_[t]->dirty |= 1;
        for (Flag& f : flags_) f.owner = f.home, f.attacker = -1, f.raised = f.owner >= 0, f.ghost->dirty |= 1, f.marker->dirty |= 1;
        for (Player& p : players_) {
            if (p.Alive()) {
                p.body->alive = false;
                corpses_.push_back({p.body, 0});
                possession_->dirty |= 1u << p.slot;
            }
            p.score = p.kills = p.deaths = 0, p.ghost->dirty |= 2 | 8;
            p.respawn = Now() + 2, p.spawn_flag = -1;
        }
        players_[0].wants_spawn = false;
        watching_ = false, view_->dirty |= 1;
        Menu(kMenuTeam);
    }

    void Balance() {  // the bots make room on the player's side
        int n[2] = {};
        for (const Player& p : players_) n[p.team]++;
        for (Player& p : players_) {
            int from = n[0] > n[1] + 1 ? 0 : n[1] > n[0] + 1 ? 1 : -1;
            if (from < 0) break;
            if (!p.bot || p.team != from) continue;
            if (p.Alive()) Kill(p, nullptr, {}), tickets_[from] += 1;
            p.team ^= 1;
            p.name = FreeName(p.team);  // a player's name is only sent with the player, so this is a new one
            link.Destroy(p.ghost);
            MakePlayer(p);
            possession_->dirty |= 1u << p.slot;
            n[from]--, n[from ^ 1]++;
        }
    }

    // Who gets the controller: the soldier while the player has one, else the menus' free camera. The game's servers had
    // the client do this with the seat change, here it is asked for.
    void Controls() {
        uint32_t soldier = LocalControl() ? LocalSoldier() : 0, manager = R32(guest.World() + 0x40);
        uint32_t list = soldier ? R32(soldier + 8 + 0xAC) : 0, seat = list ? R32(list) : 0;
        if (!manager || R32(manager + 0xC8) == seat) return;
        LOGI("bots: the controller goes to %X from %X", seat, R32(manager + 0xC8));
        X86Context& ctx = *guest.ctx;
        uint32_t esp = ctx.esp, at = (esp - 32) & ~3u;
        W32(at, 0), W32(at + 4, seat ? soldier + 8 : 0);  // the seat's number and what it is in
        ctx.esp = at - 16;
        CallGuest(ctx, 0x12CBC4, {at, 0});
        ctx.esp = esp;
    }

    void Play(double now, float dt) {
        Controls();
        if (round_over_) {
            if (now > round_over_) {
                int next = NextLevel(level_);
                if (next != level_) ChangeLevel(next);
                else NextRound();
            }
            return;
        }
        Respawns(now);
        Player& me = players_[0];
        if (me.Alive()) ReadLocal(me);
        for (Player& p : players_)
            if (p.bot && p.Alive()) Think(p, now, dt);
        Shells(now, dt);
        Flags(dt);
        static double next = 0;
        if (now > next) next = now + 5, Report();
    }

    void Report() {
        int alive = 0, moving = 0;
        for (Player& p : players_) alive += p.Alive(), moving += p.Alive() && p.body->vel.Flat() > 0.5f;
        std::string flags;
        for (Flag& f : flags_) flags += f.owner < 0 ? '-' : char('0' + f.owner);
        for (Player& p : players_)
            if (p.bot && p.Alive() && p.mind.stuck_since > 0)
                LOGI("bots:   %s stands at %.1f %.1f %.1f: flag %d goal %.1f away, path %u of %u, wants %d, stuck %d, target %d, hold %.1f", p.name.c_str(),
                     p.body->pos.x, p.body->pos.y, p.body->pos.z, p.mind.flag, (p.mind.goal - p.body->pos).Flat(), unsigned(p.mind.at),
                     unsigned(p.mind.path.size()), p.mind.wants_path, p.mind.stuck_since > 0, p.mind.target, p.mind.flag_until - Now());
        Vec3 at = players_[0].Alive() ? players_[0].body->pos : Vec3{};
        LOGI("bots: alive %d moving %d flags %s tickets %.0f %.0f, nav %u cells %u rays, player at %.1f %.1f %.1f", alive, moving,
             flags.c_str(), tickets_[0], tickets_[1], nav.cells(), nav.rays, at.x, at.y, at.z);
    }

    // ---- bots

    void Paths() {
        if (searching_ < 0) {
            for (size_t i = 0; i < players_.size() && searching_ < 0; i++) {
                Player& p = players_[next_search_ = (next_search_ + 1) % players_.size()];
                if (p.bot && p.Alive() && p.mind.wants_path) {
                    searching_ = p.slot, searched_ = p.body;
                    nav.Begin(p.body->pos, p.mind.goal);
                }
            }
            if (searching_ < 0) return;
        }
        if (!nav.Run(0.0025)) return;
        Player& p = players_[size_t(searching_)];
        searching_ = -1;
        if (p.body != searched_ || !p.Alive()) return;
        p.mind.wants_path = false;
        p.mind.path = nav.path, p.mind.at = 1;
        static int n = 0;
        if (n++ < 150)
            LOGI("bots: path of %s to %s: %u steps, %s", p.name.c_str(),
                 p.mind.flag >= 0 ? flags_[size_t(p.mind.flag)].name.c_str() : "-", unsigned(nav.path.size()),
                 nav.reached ? "reached" : "not reached");
        if (!nav.reached) p.mind.flag_until = Now() + 20;
    }

    void ChooseFlag(Player& p, double now) {
        float best = 1e9f;
        int choice = -1;
        for (size_t i = 0; i < flags_.size(); i++) {
            const Flag& f = flags_[i];
            if (f.base) continue;
            float d = (f.pos - p.body->pos).Flat();
            if (f.owner == p.team) d += f.attacker >= 0 ? 60 : 350;
            for (const Player& o : players_)
                if (&o != &p && o.team == p.team && o.mind.flag == int(i)) d += 70;
            d *= Random(0.7f, 1.4f);
            if (d < best) best = d, choice = int(i);
        }
        p.mind.flag = choice;
        if (choice < 0) return;
        Vec3 at;
        SpawnPlace(choice, at);
        p.mind.goal = at;
        p.mind.wants_path = true;
        p.mind.path.clear();
        p.mind.flag_until = now + 180;
    }

    static Vec3 Eye(const Body& b) { return b.pos + Vec3{0, b.pose == 0 ? 1.6f : b.pose == 1 ? 1.05f : 0.4f, 0}; }

    bool Sees(Player& p, Player& o) {
        Vec3 from = Eye(*p.body), to = o.body->pos + Vec3{0, 1.1f, 0}, d = to - from;
        float length = d.Length();
        if (length < 1) return true;
        Guest::Hit h = guest.Ray(from + d * (0.7f / length), to);
        uint32_t s = SoldierOf(o);
        return !h.hit || (s && h.entity - s < 0x300);
    }

    void Look(Player& p, double now) {
        Mind& m = p.mind;
        Body& b = *p.body;
        m.next_look = now + Random(0.15f, 0.3f);
        const Gun& gun = GunOf(p);
        float best = 1e9f;
        int found = -1;
        for (Player& o : players_) {
            if (!o.Alive() || o.team == p.team) continue;
            Vec3 d = o.body->pos - b.pos;
            float flat = d.Flat();
            if (flat > gun.range) continue;
            float off = std::fabs(Turn(std::atan2(-d.x, d.z) - b.yaw));
            if (off > 1.1f && flat > 12 && now - m.alarmed > 2) continue;
            float value = flat * (o.slot == m.target ? 0.6f : 1.f);
            if (value < best && Sees(p, o)) best = value, found = o.slot;
        }
        if (found >= 0) {
            if (found != m.target || now - m.last_seen > 2) m.seen_since = now, Aim(p, now);
            m.target = found, m.last_seen = now, m.seen_at = players_[size_t(found)].body->pos;
        } else if (m.target >= 0 && now - m.last_seen > 4) {
            m.target = -1;
        }
    }

    // where the next burst goes, a little off
    void Aim(Player& p, double now) {
        Mind& m = p.mind;
        float settle = std::exp(-float(now - m.seen_since) / 1.2f), off = GunOf(p).spread + 0.035f * settle;
        std::normal_distribution<float> n(0, off);
        m.error_yaw = n(random_), m.error_pitch = n(random_) * 0.7f;
    }

    bool Walk(Player& p, Vec3 wish, float dt) {
        Body& b = *p.body;
        float speed = wish.Flat();
        if (speed < 0.1f) {
            b.vel = {};
            return true;
        }
        for (const Player& o : players_) {  // not through each other
            if (&o == &p || !o.Alive()) continue;
            Vec3 d = b.pos - o.body->pos;
            float flat = d.Flat();
            if (flat < 1.1f && flat > 0.01f && std::fabs(d.y) < 1.8f) wish = wish + Vec3{d.x, 0, d.z} * ((1.1f - flat) * 3 / flat);
        }
        Vec3 to = b.pos + wish * dt, at;
        to.y = b.pos.y;
        Vec3 ahead = b.pos + wish * ((speed * dt + 0.35f) / speed);
        // a path was checked when it was found; a corner of it that still catches is squeezed past
        bool squeeze = p.mind.squeeze_until > Now();
        if (!squeeze && nav.ray(b.pos + Vec3{0, 0.9f, 0}, ahead + Vec3{0, 0.9f, 0}, at)) {
            b.vel = {};
            return false;
        }
        if (!nav.ray({to.x, b.pos.y + (squeeze ? 1.7f : 1.1f), to.z}, {to.x, b.pos.y - 3, to.z}, at)) {
            // the ground has cracks: across one, straight for the path's next point
            const Mind& m = p.mind;
            if (m.at >= m.path.size()) {
                b.vel = {};
                return false;
            }
            Vec3 d = m.path[m.at] - b.pos;
            at.y = b.pos.y + d.y * std::min(1.f, speed * dt / std::max(0.1f, d.Flat()));
        }
        to.y = at.y > b.pos.y ? std::min(at.y, b.pos.y + 6 * dt) : std::max(at.y, b.pos.y - 9 * dt);
        b.vel = (to - b.pos) * (1 / dt);
        b.pos = to;
        return true;
    }

    void Think(Player& p, double now, float dt) {
        Mind& m = p.mind;
        Body& b = *p.body;
        const Gun& gun = GunOf(p);
        if (now > m.next_look) Look(p, now);
        if (m.flag < 0 || now > m.flag_until) ChooseFlag(p, now);
        if (m.flag >= 0 && !m.wants_path && m.at >= m.path.size()) {  // there: hold it until it is ours and quiet
            const Flag& f = flags_[size_t(m.flag)];
            if ((b.pos - f.pos).Flat() > kFlagRadius) m.flag_until = std::min(m.flag_until, now + 2);
            if (f.owner == p.team && f.attacker < 0) m.flag_until = std::min(m.flag_until, now + Random(3, 10));
        }
        Player* enemy = m.target >= 0 && players_[size_t(m.target)].Alive() ? &players_[size_t(m.target)] : nullptr;
        if (!enemy) m.target = -1;
        bool visible = enemy && now - m.last_seen < 0.5, fighting = visible && now - m.seen_since > 0.35;

        // along the path
        Vec3 wish;
        while (m.at < m.path.size() && (m.path[m.at] - b.pos).Flat() < 0.9f) m.at++;
        float pace = fighting ? 2.8f : 6.2f;
        float far = enemy ? (enemy->body->pos - b.pos).Flat() : 0;
        if (m.at < m.path.size()) {
            if (Pick(6) == 0)  // straight on where that works
                for (size_t k = std::min(m.at + 4, m.path.size() - 1); k > m.at; k--)
                    if ((m.path[k] - b.pos).Flat() < 11 && nav.Line(b.pos, m.path[k])) {
                        m.at = k;
                        break;
                    }
            Vec3 d = m.path[m.at] - b.pos;
            wish = Vec3{d.x, 0, d.z} * (pace / std::max(0.1f, d.Flat()));
        }
        bool still = fighting && now - m.seen_since < 8 && far > 25 && (gun.burst == 1 || gun.burst >= 10);
        if (fighting && (m.at >= m.path.size() || still)) {
            if (now > m.next_strafe) m.strafe = float(Pick(3) - 1), m.next_strafe = now + Random(0.6f, 1.8f);
            Vec3 d = enemy->body->pos - b.pos;
            wish = still ? Vec3{} : Vec3{-d.z, 0, d.x} * (m.strafe * 2.4f / std::max(0.1f, far));
        }
        b.pose = fighting && far > 25 && (still || m.at >= m.path.size()) ? 1 : 0;
        if (!Walk(p, wish, dt)) {
            if (!m.stuck_since) m.stuck_since = now;
            if (now - m.stuck_since > 0.3) {
                m.stuck_since = 0;
                if (m.at < m.path.size() && now - m.squeeze_until > 3) m.squeeze_until = now + 1.2;
                else m.path.clear(), m.wants_path = true;
            }
        } else {
            m.stuck_since = 0;
        }

        // turning
        float yaw = b.yaw, pitch = 0;
        if (enemy && (visible || now - m.last_seen < 3)) {
            Vec3 to = (visible ? enemy->body->pos : m.seen_at) + Vec3{0, enemy->body->pose == 0 ? 1.15f : 0.7f, 0}, d = to - Eye(b);
            yaw = std::atan2(-d.x, d.z) + m.error_yaw;
            pitch = kPitchUp * std::atan2(d.y, std::max(0.1f, d.Flat())) + m.error_pitch;
        } else if (now - m.alarmed < 3 && m.target < 0) {
            yaw = b.yaw + 2;
        } else if (b.vel.Flat() > 0.5f) {
            yaw = std::atan2(-b.vel.x, b.vel.z);
        } else {
            yaw = b.yaw + std::sin(float(now) * 0.5f + float(p.slot)) * 0.2f;
        }
        float turn = Turn(yaw - b.yaw), most = (enemy ? 6.f : 4.f) * dt;
        b.yaw = Turn(b.yaw + std::clamp(turn, -most, most));
        b.pitch += std::clamp(pitch - b.pitch, -3 * dt, 3 * dt);

        // a grenade now and then
        if (fighting && far > 9 && far < 28 && now > m.next_grenade && (KitName(p) == "assault" || KitName(p) == "support")) {
            bool first = m.next_grenade == 0;
            m.next_grenade = now + Random(first ? 1.f : 14.f, first ? 8.f : 35.f);
            if (!first) {
                float up = 0.6f, flat = std::sqrt(far * 9.8f / std::sin(2 * up)) * 0.92f;
                Vec3 d = (enemy->body->pos - b.pos) * (1 / far);
                Launch(kGrenade, 0, p.slot, Eye(b), Vec3{d.x * flat * std::cos(up), flat * std::sin(up), d.z * flat * std::cos(up)}, 110, 8, 3.2);
            }
        }

        // shooting
        b.reload = now < m.reloaded;
        if (fighting && now > m.reloaded + 2.2 && now > m.next_shot && std::fabs(turn) < most + 0.05f) {
            if (m.shots_left <= 0) m.shots_left = gun.burst == 1 ? 1 : gun.burst / 2 + Pick(gun.burst), Aim(p, now);
            b.shots++, m.clip--, m.shots_left--;
            m.next_shot = now + 1 / gun.rate;
            if (m.shots_left <= 0) m.next_shot += gun.burst == 1 ? Random(0, 0.5f) : Random(0.25f, 0.8f);
            if (m.clip <= 0) m.clip = gun.clip, m.reloaded = now + 0.3;
        }
        b.ghost->dirty |= 4 | 8;
    }

    static constexpr float kTickets = 100, kFlagRadius = 16, kPitchUp = 1;
    bool running_ = false, watching_ = false;
    int level_ = 0, menu_state_ = kMenuInGame, winner_ = 0;
    bool changing_ = false;  // the client leaves its level: waiting for its objects to go before it loads the next
    std::string sides_[2];
    float tickets_[2] = {kTickets, kTickets};
    uint32_t bullet_ = 0;
    Vec3 bullet_at_;
    double next_correction_ = 0, last_tick_ = 0, round_over_ = 0;
    Ghost *root_ = nullptr, *teams_[2] = {}, *possession_ = nullptr, *menu_ = nullptr, *camera_ = nullptr, *overview_ = nullptr,
          *view_ = nullptr;
    std::vector<Player> players_;
    std::vector<Flag> flags_;
    std::vector<Kit> kits_;
    std::vector<Corpse> corpses_;
    std::vector<std::shared_ptr<Shell>> shells_;
    std::vector<Strike> strikes_;
    int searching_ = -1;
    size_t next_search_ = 0;
    std::shared_ptr<Body> searched_;
    std::mt19937 random_{std::random_device{}()};
};

Match* match = nullptr;

}  // namespace
}  // namespace bots

using bots::match;

// FrontEnd::update: with bots wanted there is nobody to sign in to. Its events 41 and 54 lead past that to the main
// menu, where the match is joined. Back here after it, the game returns to the single player program, its main menu: as
// Play Offline does (7: the single player image, then the launch), without closing everything down first, which hangs
// after a match and is not needed for a new image.
bool join = false, joined = false;
// The launch frees its sound banks first, and after a match XACT waits there for good on a voice still playing.
X86_EXTERN_FUNC(__imp__sub_0001FB03);
X86_FUNC(sub_0001FB03) {
    if (!joined) __imp__sub_0001FB03(ctx, base);
    else Return(ctx, ctx.eax, 0);
}
X86_EXTERN_FUNC(__imp__sub_0008FF82);
X86_FUNC(sub_0008FF82) {
    uint32_t menu = ctx.ecx;
    __imp__sub_0008FF82(ctx, base);
    uint32_t state = R32(menu + 0x14);
    if (!state || !(game::g_bots || joined)) return;
    uint32_t name = state + 4, length = R32(name + 0x14);
    std::string now(static_cast<char*>(HostPtr(R32(name + 0x18) >= 16 ? R32(name + 4) : name + 4)), std::min(length, 64u));
    uint32_t event = now == "FrontEnd: SelectAccount" ? 41 : now == "FrontEnd: MainScreen" ? 54 : 0;
    static int wait = 0;
    if (joined) {
        if (match || now != "FrontEnd: SelectAccount") return;
        uint32_t app = R32(0x45C3B8), vt = R32(app);
        ctx.ecx = app;
        CallGuest(ctx, R32(vt + 0x28), {7});
        ctx.ecx = app;
        CallGuest(ctx, R32(vt + 0x30), {});
        return;
    }
    if (now == "FrontEnd: Interactive" && ++wait > 30) join = joined = true, wait = 0;
    if (!event || ++wait < 30) return;
    wait = 0;
    uint32_t eax = ctx.eax;
    ctx.ecx = menu;
    CallGuest(ctx, 0x8FFAD, {event});
    ctx.eax = eax;
}

// OnlinePlugin::update, every frame: the server's tick, and the connection to it
X86_EXTERN_FUNC(__imp__sub_00019060);
X86_FUNC(sub_00019060) {
    if (join) {
        join = false;
        match = new bots::Match;
        if (match->Start()) {
            uint32_t plugin = ctx.ecx, esp = ctx.esp;
            std::string address = "127.0.0.9:" + std::to_string(match->port);
            uint32_t at = (esp - 64) & ~3u;
            std::memcpy(HostPtr(at), address.c_str(), address.size() + 1);
            ctx.esp = at - 16;
            ctx.ecx = plugin + 0x20;
            CallGuest(ctx, 0x117FC, {at});
            ctx.ecx = plugin;
            ctx.esp = esp;
            *static_cast<uint8_t*>(HostPtr(plugin + 0x1B)) = 1;
            *static_cast<uint8_t*>(HostPtr(plugin + 0x1C)) = 1;
            LOGI("bots: connecting the game to its local match at %s", address.c_str());
        } else {
            match = nullptr;
        }
    }
    if (match && match->over) match->link.Close(), delete match, match = nullptr;
    if (match) match->Tick(ctx);
    __imp__sub_00019060(ctx, base);
}

// ServerConnection::onCustomChallenge: without a session ticket from the Xbox Live backend it answers 2, fail the
// connection. 1 carries on without one.
X86_EXTERN_FUNC(__imp__sub_0005254D);
X86_FUNC(sub_0005254D) {
    if (R32(ctx.ecx + 0xD28)) return __imp__sub_0005254D(ctx, base);
    Return(ctx, 1, 2);
}

// The session's end, told to the Xbox Live session and its player list: in a local match there is neither, and this
// doesn't check for that.
X86_EXTERN_FUNC(__imp__sub_0005FBA2);
X86_FUNC(sub_0005FBA2) {
    if (!joined) return __imp__sub_0005FBA2(ctx, base);
    if (match) match->over = true;  // the level is about to go
    Return(ctx, 1, 3);
}

// The presence object reports the player's state to the Xbox Live session (0x5F594), which doesn't exist without the
// Live service ([0x447E88]); these four use it without checking. In a local match they have nothing to report to.
bool NoLive() { return joined && !R32(0x447E88); }
X86_EXTERN_FUNC(__imp__sub_000606B7);
X86_FUNC(sub_000606B7) {  // the player's playing state: kept, not reported
    if (!NoLive()) return __imp__sub_000606B7(ctx, base);
    *static_cast<uint8_t*>(HostPtr(ctx.ecx + 0xCD)) = uint8_t(R32(ctx.esp + 4));
    Return(ctx, 0, 1);
}
#define BOTS_NO_LIVE(va, args)                                     \
    X86_EXTERN_FUNC(__imp__sub_##va);                              \
    X86_FUNC(sub_##va) {                                           \
        if (!NoLive()) return __imp__sub_##va(ctx, base);          \
        Return(ctx, 0, args);                                      \
    }
BOTS_NO_LIVE(00060643, 1)
BOTS_NO_LIVE(0006066E, 1)
BOTS_NO_LIVE(000607AB, 1)

// what the client tells the server, read where it is said
#define BOTS_REQUEST(va, code, value)                     \
    X86_EXTERN_FUNC(__imp__sub_##va);                     \
    X86_FUNC(sub_##va) {                                  \
        if (match) match->Request(code, value);           \
        __imp__sub_##va(ctx, base);                       \
    }
BOTS_REQUEST(00053168, 0x17, R32(ctx.esp + 4))  // team
BOTS_REQUEST(000531A5, 0x18, R32(ctx.esp + 4))  // kit
BOTS_REQUEST(000530E8, 0x15, R32(ctx.esp + 4))  // menu button
BOTS_REQUEST(00053137, 0x16, 0)                 // suicide
BOTS_REQUEST(0005302C, 0x12, R32(ctx.esp + 4))  // spawn marker
BOTS_REQUEST(00053073, 0x13, 0)                 // no spawn marker

// the kit menu: its line and the team into the kit's index
X86_EXTERN_FUNC(__imp__sub_000E0832);
X86_FUNC(sub_000E0832) {
    __imp__sub_000E0832(ctx, base);
    if (match) match->menu_kit = int(ctx.eax);
}

X86_EXTERN_FUNC(__imp__sub_00052B11);
X86_FUNC(sub_00052B11) {
    if (match) match->LevelLoaded();
    __imp__sub_00052B11(ctx, base);
}

// Bullets, anyone's: the client flies them all and only the server counts what they do. A bullet tells its owner which
// soldier it hit (1212C4).
X86_EXTERN_FUNC(__imp__sub_001D9F10);
X86_FUNC(sub_001D9F10) {
    if (match) match->Bullet(ctx.ecx, R32(ctx.esp + 16));
    __imp__sub_001D9F10(ctx, base);
    if (match) match->Bullet(0, 0);
}
X86_EXTERN_FUNC(__imp__sub_001212C4);
X86_FUNC(sub_001212C4) {
    if (match) match->SoldierHit(R32(ctx.ecx + 8), R32(ctx.esp + 4));
    __imp__sub_001212C4(ctx, base);
}

X86_EXTERN_FUNC(__imp__sub_001E8D80);
X86_FUNC(sub_001E8D80) {
    if (match) match->ExactAim(ctx.eax, ctx.esi);
    __imp__sub_001E8D80(ctx, base);
}
