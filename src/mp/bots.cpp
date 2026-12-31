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
#include <string_view>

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
extern uint32_t g_bots_mode;     // setting: 0 Conquest, 1 Capture the Flag
}

namespace bots {
namespace {

enum GhostType : uint8_t {
    kPlayer = 0, kSoldier = 1, kTeam = 5, kCapturePoint = 6, kSpawnMarker = 7, kPickup = 4, kMapMarker = 8, kMissile = 9, kHudIcon = 0xA, kClockLine = 0xB, kGrenade = 0xE, kExplosionPack = 0xF, kMenu = 0xC, kView = 0xD, kWorldRoot = 0x12, kCamera = 0x17,
    kLevelSettings = 0x13, kPossession = 0x19, kVehicle = 2, kComponent = 0x1C, kSimulation = 0x11
};
enum CameraMode { kCameraPlayer = 3, kCameraStill = 9 };
enum MenuState { kMenuSpawn = 1, kMenuInGame = 4, kMenuRoundEnd = 0xA, kMenuTeam = 0xC, kMenuKit = 0xD };
constexpr int kSlots = 24;
constexpr uint32_t kInteract = 0x1000;  // the game's button for getting in or out of a vehicle (B; LB in the Call of Duty layout)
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

struct Vehicle;
struct Body {  // a living or dying soldier
    Ghost* ghost = nullptr;
    Vec3 pos, vel;
    Vec3 paced, pace;  // the player's: where he was, and how he moves
    float yaw = 0, pitch = 0, health = 100;
    bool seat_aim = false;              // in an open seat: the client takes his aim in the seat's frame, these
    float seat_yaw = 0, seat_pitch = 0;
    double seated_at = 0;               // when the client had him in his seat
    int kit = 0, pose = 0, state = 0, weapon = 0, shots = 0;
    bool reload = false, alive = true, armed = false;
    uint32_t ammo[8] = {};  // the player's, clip and reserve together, by weapon
    Vehicle* vehicle = nullptr;  // riding in, and which seat
    int seat = -1;
    bool seated = false;  // the client has put the soldier in the seat
    bool outside = true;  // after getting out: the client has the soldier back in the world
    std::vector<uint32_t> kept;  // the player's magazines while in a vehicle: the correction out of it empties them
};

struct Mind {  // what a bot is up to
    std::vector<Vec3> path;
    size_t at = 0;
    bool wants_path = false;
    int flag = -1, target = -1, shots_left = 0, clip = 30;
    float car_best = 0;   // the nearest a bot driving has come to its flag
    int car_seat = 0;     // the seat of m.car he goes for: 0 to drive, else to ride
    double car_until = 0;  // when he gives up going for it
    float avoid = 0;          // which way to turn from a wall beside the way ahead, until avoid_until
    double avoid_until = 0;
    float reverse_turn = 0;
    Vehicle* car = nullptr;  // on the way to drive it
    double next_car = 0, next_gun = 0;
    int car_stuck = 0;
    int boxed = 0;  // searches in a row that got nowhere at all
    Vec3 goal, seen_at;
    double flag_until = 0, next_look = 0, seen_since = 0, last_seen = -100, next_shot = 0, next_strafe = 0, reloaded = 0,
           stuck_since = 0, squeeze_until = 0, alarmed = -100, next_grenade = 0;
    float error_yaw = 0, error_pitch = 0, strafe = 0;
};

struct Player {
    Ghost* ghost = nullptr;
    int slot = 0, team = 0, kit = 0, score = 0, kills = 0, deaths = 0, captures = 0;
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
    // Capture the Flag: no flags to hold but places to start from, each side's flag, and the stand it belongs on
    enum Kind { kHold, kStart, kBanner, kStand } kind = kHold;
    int carrier = -1;    // who has a side's flag, his slot
    bool away = false;   // not on its stand
    double return_at = 0;  // lying about: when it goes back by itself
    Ghost* icon = nullptr;
    bool Start() const { return kind == kHold || kind == kStart; }  // a place to come back to life at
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

// Capture the Flag: each side's stand and the places it starts from, side 0's first. Chosen like the flags above: the
// level files have none. The ways between them were checked with the level's own ground and buildings.
struct CtfSide {
    Vec3 stand;
    FlagSpot start[3];
};
const CtfSide kCtf[][2] = {
    {  // BackStab
        {{547.5f, 12.15f, 735.5f},
         {{"Camo Tent", {504.5f, 13.23f, 723.5f}, 0, true},
          {"Lower Slope", {480.5f, 9.33f, 687.5f}, 0, true},
          {"Power Line", {606.5f, 12.2f, 720.5f}, 0, true}}},
        {{690.5f, 10.82f, 376.5f},
         {{"Trenches", {678.5f, 8.4f, 315.5f}, 1, true},
          {"East Flat", {753.5f, 7.73f, 369.5f}, 1, true},
          {"Supply Road", {723.5f, 8.2f, 315.5f}, 1, true}}},
    },
    {  // DeadlyPass
        {{689.5f, -22.71f, 496.5f},
         {{"East Ruins", {747.5f, -23.63f, 513.5f}, 0, true},
          {"East Fence", {747.5f, -22.74f, 555.5f}, 0, true},
          {"East Road", {744.5f, -23.16f, 468.5f}, 0, true}}},
        {{295.5f, -26.08f, 549.5f},
         {{"West Ruins", {231.5f, -27.44f, 543.5f}, 1, true},
          {"Ruins South", {243.5f, -26.94f, 585.5f}, 1, true},
          {"West Road", {231.5f, -27.77f, 501.5f}, 1, true}}},
    },
    {  // BridgeTooFar
        {{782.5f, 0.97f, 508.5f},
         {{"Repair Yard", {843.5f, 0.97f, 498.5f}, 0, true},
          {"Eastern Container Area", {831.5f, 0.97f, 558.5f}, 0, true},
          {"Chinese Base", {831.5f, 0.97f, 456.5f}, 0, true}}},
        {{402.5f, 0.97f, 652.5f},
         {{"Western Docks", {330.5f, 0.97f, 663.5f}, 1, true},
          {"Container Storage", {327.5f, 0.97f, 621.5f}, 1, true},
          {"Dock Road", {414.5f, 0.97f, 609.5f}, 1, true}}},
    },
    {  // Dammage
        {{274.5f, 1.21f, 712.5f},
         {{"Temple Shore", {336.5f, 2.85f, 735.5f}, 0, true},
          {"Temple Gate", {274.5f, 2.92f, 675.5f}, 0, true},
          {"Harbour West", {393.5f, 2.75f, 714.5f}, 0, true}}},
        {{507.5f, 6, 444.5f},
         {{"Collapsed Tunnel", {549.5f, 6, 459.5f}, 1, true},
          {"Street East", {568.5f, 6, 476.5f}, 1, true},
          {"Flooded Street", {489.5f, 1.15f, 507.5f}, 1, true}}},
    },
    {  // HarborEdge
        {{407.5f, 5.99f, 401.5f},
         {{"Station Road", {384.5f, 5.99f, 456.5f}, 0, true},
          {"Parking Deck", {465.5f, 6.24f, 393.5f}, 0, true},
          {"Station Yard", {354.5f, 5.99f, 423.5f}, 0, true}}},
        {{551.5f, -0.01f, 704.5f},
         {{"US Landing", {585.5f, -0.01f, 738.5f}, 1, true},
          {"Pipe Yard", {582.5f, -0.01f, 672.5f}, 1, true},
          {"Docks", {561.5f, -0.01f, 627.5f}, 1, true}}},
    },
    {  // Honor
        {{630.5f, 5.35f, 474.5f},
         {{"Temple Road", {615.5f, 10.31f, 414.5f}, 0, true},
          {"East Bank", {675.5f, 12.04f, 432.5f}, 0, true},
          {"Eastern Flats", {723.5f, 5.9f, 462.5f}, 0, true}}},
        {{361.5f, 14.89f, 583.5f},
         {{"Hillside", {369.5f, 24.53f, 651.5f}, 1, true},
          {"Upper Village", {399.5f, 23.26f, 621.5f}, 1, true},
          {"Lower Valley", {285.5f, 4.48f, 606.5f}, 1, true}}},
    },
    {  // LittleBigEye
        {{645.5f, 19.18f, 744.5f},
         {{"Farm Field", {642.5f, 17.14f, 807.5f}, 0, true},
          {"Donkey Farm", {699.5f, 16.63f, 816.5f}, 0, true},
          {"Corn Fields", {609.5f, 17.07f, 780.5f}, 0, true}}},
        {{342.5f, 29.88f, 402.5f},
         {{"Small Village", {282.5f, 17.31f, 345.5f}, 1, true},
          {"Village Fields", {273.5f, 17.15f, 387.5f}, 1, true},
          {"West Fields", {273.5f, 17.14f, 429.5f}, 1, true}}},
    },
    {  // MissileCrisis
        {{621.5f, 120.82f, 254.5f},
         {{"Silo Road", {681.5f, 123.69f, 222.5f}, 0, true},
          {"Factory Sheds", {537.5f, 114.4f, 252.5f}, 0, true},
          {"Container Yard", {640.5f, 120.79f, 223.5f}, 0, true}}},
        {{378.5f, 88.21f, 621.5f},
         {{"Ravine", {353.5f, 84.58f, 637.5f}, 1, true},
          {"Lower Ravine", {312.5f, 76.82f, 660.5f}, 1, true},
          {"EU Base", {232.5f, 71.42f, 712.5f}, 1, true}}},
    },
    {  // ColdFront
        {{367.5f, 17.66f, 655.5f},
         {{"Lower Bowl", {342.5f, 3.08f, 720.5f}, 0, true},
          {"Bowl Road", {384.5f, 2.79f, 732.5f}, 0, true},
          {"West Bowl", {300.5f, 3.55f, 714.5f}, 0, true}}},
        {{510.5f, 7.19f, 360.5f},
         {{"Ruins", {576.5f, 7.19f, 369.5f}, 1, true},
          {"Ruins North", {510.5f, 9.03f, 300.5f}, 1, true},
          {"Pass Road", {618.5f, 6.52f, 381.5f}, 1, true}}},
    },
    {  // RussianBorder
        {{651.5f, 0.1f, 407.5f},
         {{"Train Yard", {645.5f, 0.05f, 372.5f}, 0, true},
          {"Sidings", {648.5f, 0.12f, 330.5f}, 0, true},
          {"Freight House", {660.5f, 0.28f, 465.5f}, 0, true}}},
        {{405.5f, 0.17f, 546.5f},
         {{"EU Ramp", {399.5f, -0.21f, 615.5f}, 1, true},
          {"The Factory", {432.5f, 0.07f, 588.5f}, 1, true},
          {"Edge of Town", {468.5f, 0.06f, 630.5f}, 1, true}}},
    },
    {  // SpecialOp
        {{440.5f, 39.82f, 205.5f},
         {{"Chinese Base", {541.5f, 39.85f, 232.5f}, 0, true},
          {"Loading Bay", {413.5f, 39.82f, 235.5f}, 0, true},
          {"Flight Line", {480.5f, 39.82f, 232.5f}, 0, true}}},
        {{470.5f, 23.77f, 430.5f},
         {{"The Crossing", {436.5f, 23.78f, 428.5f}, 1, true},
          {"Valley Road", {510.5f, 23.78f, 429.5f}, 1, true},
          {"Valley Road East", {552.5f, 23.78f, 428.5f}, 1, true}}},
    },
    {  // TheBlackGold
        {{925.5f, 14.83f, 128.5f},
         {{"Container Post", {951.5f, 21.33f, 78.5f}, 0, true},
          {"South Hill", {879.5f, 22.53f, 99.5f}, 0, true},
          {"East Slope", {918.5f, 17.95f, 210.5f}, 0, true}}},
        {{633.5f, 4.91f, 251.5f},
         {{"Airfield West", {690.5f, 4.77f, 261.5f}, 1, true},
          {"US Air Base", {729.5f, 4.62f, 279.5f}, 1, true},
          {"West Hill", {609.5f, 23.23f, 210.5f}, 1, true}}},
    },
    {  // TheNest
        {{741.5f, 30.04f, 392.5f},
         {{"MEC Base", {804.5f, 30.57f, 387.5f}, 0, true},
          {"Radar Station", {807.5f, 30.57f, 429.5f}, 0, true},
          {"Warehouse", {765.5f, 28.69f, 450.5f}, 0, true}}},
        {{489.5f, 26.42f, 528.5f},
         {{"The West Bridge", {435.5f, 29.5f, 573.5f}, 1, true},
          {"Village Street", {492.5f, 26.39f, 603.5f}, 1, true},
          {"Mosaic Square", {498.5f, 24.62f, 645.5f}, 1, true}}},
    },
};
static_assert(std::size(kCtf) == std::size(kLevels));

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

// ---- vehicles

// The vehicles a level can load, by their resource names. The client's table of them keeps only a hash of the name.
constexpr const char* kVehicleNames[] = {
    "Objects/Weapons/Stationary/AC_Kord/AC_Kord_pod.god:Gameplay_AC_Kord_pod",
    "Objects/Weapons/Stationary/AC_Kord/AC_Kord_stationary.god:Gameplay_AC_Kord_Stationary",
    "Objects/Weapons/Stationary/ATGM_launcher/ATGM_Stationary.god:US_ATGM_Stationary",
    "Objects/Weapons/Stationary/CH_Type87/CH_Type87_pod.god:Gameplay_CH_Type87_pod",
    "Objects/Weapons/Stationary/CH_Type87/CH_Type87_stationary.god:Gameplay_CH_Type87_stationary",
    "Objects/Weapons/Stationary/CH_W85/CH_W85_pod.god:Gameplay_CH_W85_pod",
    "Objects/Weapons/Stationary/CH_W85/CH_W85_stationary.god:Gameplay_CH_W85_Stationary",
    "Objects/Weapons/Stationary/US_M2/US_M2_Stationary.god:US_M2_Stationary",
    "Objects/Weapons/Stationary/US_M2/US_M2_pod.god:Gameplay_US_M2_vehicle",
    "Objects/Weapons/Stationary/US_MK19/MK19_stationary.god:Gameplay_US_MK19",
    "Objects/Weapons/Stationary/US_MK19/US_MK19_Pod.god:MK19_Pod",
    "Objects/Weapons/Stationary/US_STINGER/stinger.god:Gameplay_Stinger_launcher",
    "Objects/vehicles/Air/AC_Hind/DES/AC_Hind_DES.god:Gameplay_AC_Hind",
    "Objects/vehicles/Air/CH_WZ-9/CH_WZ-9.god:Gameplay_CH_WZ_9",
    "Objects/vehicles/Air/EU_Tiger/TEM/EU_Tiger_TEM.god:EA_Tiger_Vehicle",
    "Objects/vehicles/Air/US_Apache/TEM/US_Apache_TEM.god:US_Apache_Vehicle",
    "Objects/vehicles/Air/US_Blackhawk/GEN/US_Blackhawk_GEN.god:US_Blackhawk",
    "Objects/vehicles/Air/US_Littlebird/TEM/US_Littlebird_TEM.god:US_Littlebird_Vehicle",
    "Objects/vehicles/Land/AC-2S25/AC_2S25.god:Gameplay_2S25",
    "Objects/vehicles/Land/AC_Bmp2/DES/AC_Bmp2_DES.god:Gameplay_BMP2",
    "Objects/vehicles/Land/AC_Otokar/DES/AC_Otokar_DES.god:Gameplay_AC_Otokar",
    "Objects/vehicles/Land/AC_Pickup/DES/Ac_Pickup_DES.god:Gameplay_AC_Pickup",
    "Objects/vehicles/Land/AC_Sedan/DES/AC_Sedan_DES.god:Gameplay_AC_Sedan",
    "Objects/vehicles/Land/AC_Shilka/TEM/AC_Shilka_TEM.god:Gamplay_AC_Shilka",
    "Objects/vehicles/Land/CH-T98/TEM/CH_T98_TEM.god:Gameplay_CH_T98",
    "Objects/vehicles/Land/CH_BK-1990/CH_BK-1990.god:Gameplay_CH_BK_1990",
    "Objects/vehicles/Land/CH_Bmd3/TEM/Ch_Bmd3_TEM.god:Gamplay_CH_BMD3",
    "Objects/vehicles/Land/CH_FAV/TEM/CH_FAV_TEM.god:CH_FAV_Vehicle",
    "Objects/vehicles/Land/EU_Leopard2A5/TEM/EU_Leopard2A5_TEM.god:Gameplay_EU_Leopard_TEM",
    "Objects/vehicles/Land/EU_M6/TEM/EU_M6_TEM.god:Gameplay_EU_M6_TEM",
    "Objects/vehicles/Land/EU_Mowag/TEM/EU_Mowag_TEM.god:EU_Mowag_Vehicle",
    "Objects/vehicles/Land/EU_Strf90/TEM/EU_Strf90.god:Gameplay_strf90",
    "Objects/vehicles/Land/EU_T90/TEM/EU_T90_TEM.god:Gameplay_EU_T_90_TEM",
    "Objects/vehicles/Land/US_Abrams/TEM/US_Abrams_TEM.god:Gameplay_US_Abrams_TEM",
    "Objects/vehicles/Land/US_Dpv/TEM/US_Dpv_TEM.god:Gameplay_US_DPV",
    "Objects/vehicles/Land/US_Humvee/TEM/US_Humvee_TEM.god:US_Humvee_Vehicle",
    "Objects/vehicles/Land/US_Lav/TEM/US_LAV_TEM.god:Gameplay_USA_LAV_TEM",
    "Objects/vehicles/Land/US_M6/TEM/US_M6_TEM.god:Gameplay_US_M6_TEM",
    "Objects/vehicles/Water/AC_PBL/DES/AC_PBL_DES.god:Gameplay_PBL",
    "Objects/vehicles/Water/US_Stinger/TEM/US_Stinger_TEM.god:Gameplay_Stinger_Vehicle",
};

// the game's name hash (0x10EA5D): case-blind
uint32_t ResHash(std::string_view s) {
    uint32_t h = 0x012D39BE;
    for (char ch : s) {
        int c = static_cast<signed char>(ch);
        if (c >= 'A' && c <= 'Z') c += 0x20;
        h = h * 31u ^ uint32_t(c);
    }
    return h >> 16 | h << 16;
}

// Where each side's vehicles stand at the start of a round: the record name (the part after ':'), the side, x, z and the
// heading, in degrees from +z toward +x. Placed by hand: the level files don't say where they were.
// A map's vehicles: the template, its side, and a place to look for room near (0, 0: near the side's base). Where they
// stand is found when the round begins, on open, level, dry ground (or deep water for a boat), clear of the soldiers'
// spawn ring and of each other.
struct VehicleSpot {
    const char* record;
    int team;
    float x = 0, z = 0;
};
// A fixed gun: what it is, where its tripod stands and which way it looks. Whoever gets to it first may use it. The places
// are open, level ground round the flags with a wide view toward either side's base, found with the game's own rays.
struct GunSpot {
    const char* record;
    float x, y, z, yaw;
};
std::span<const GunSpot> GunSpots(int level, bool ctf) {
    if (ctf) {  // the one map with a gun in this mode
        static const GunSpot kPass[] = {{"US_ATGM_Stationary", 525.8f, -22.0f, 511.1f, 4.71f}, {"US_ATGM_Stationary", 494.5f, -22.0f, 504.6f, 1.05f}};
        return level == 1 ? kPass : std::span<const GunSpot>{};
    }
    static const GunSpot kBackstab[] = {
        {"Gameplay_Stinger_launcher", 857.6f, 3.5f, 149.9f, 5.76f}, {"Gameplay_AC_Kord_pod", 672.5f, 14.8f, 366.5f, 2.44f},
        {"Gameplay_US_M2_vehicle", 661.5f, 14.4f, 377.5f, 5.76f}, {"US_ATGM_Stationary", 521.5f, 9.0f, 505.0f, 2.44f},
        {"Gameplay_US_M2_vehicle", 527.8f, 8.5f, 516.5f, 6.11f}, {"Gameplay_AC_Kord_pod", 531.4f, 15.0f, 751.1f, 2.62f},
        {"Gameplay_US_M2_vehicle", 544.0f, 12.1f, 737.5f, 5.24f}, {"Gameplay_AC_Kord_pod", 337.3f, 31.3f, 875.8f, 2.44f},
    };
    static const GunSpot kDeadlyPass[] = {
        {"Gameplay_AC_Kord_pod", 102.6f, -29.0f, 511.8f, 1.57f}, {"Gameplay_AC_Kord_pod", 247.6f, -27.2f, 540.9f, 4.54f},
        {"Gameplay_AC_Kord_pod", 267.0f, -27.1f, 533.9f, 1.75f}, {"Gameplay_AC_Kord_pod", 525.8f, -22.0f, 511.1f, 4.71f},
        {"Gameplay_AC_Kord_pod", 494.5f, -22.0f, 504.6f, 1.05f}, {"Gameplay_AC_Kord_pod", 704.0f, -22.4f, 515.5f, 4.71f},
        {"Gameplay_AC_Kord_pod", 726.4f, -23.1f, 520.3f, 1.57f}, {"Gameplay_AC_Kord_pod", 936.9f, -28.7f, 515.6f, 4.71f},
    };
    static const GunSpot kBridgeTooFar[] = {
        {"Gameplay_Stinger_launcher", 223.7f, 1.0f, 566.4f, 1.75f}, {"Gameplay_CH_W85_pod", 358.8f, 1.3f, 580.1f, 3.49f},
        {"Gameplay_US_M2_vehicle", 351.6f, 1.0f, 590.2f, 1.92f}, {"Gameplay_CH_W85_pod", 547.9f, 12.0f, 524.8f, 4.89f},
        {"MK19_Pod", 523.4f, 12.0f, 524.9f, 1.75f}, {"Gameplay_CH_W85_pod", 857.5f, 1.0f, 608.0f, 4.71f},
        {"Gameplay_US_M2_vehicle", 867.4f, 1.0f, 590.7f, 2.97f}, {"Gameplay_CH_W85_pod", 851.8f, 1.0f, 425.8f, 4.89f},
    };
    static const GunSpot kDammage[] = {
        {"Gameplay_US_M2_vehicle", 672.0f, 10.0f, 470.5f, 5.24f}, {"Gameplay_CH_W85_pod", 535.9f, 6.0f, 433.2f, 1.22f},
        {"Gameplay_US_M2_vehicle", 519.8f, 6.0f, 442.1f, 5.41f}, {"Gameplay_CH_Type87_pod", 415.5f, 6.0f, 416.0f, 1.75f},
        {"MK19_Pod", 421.0f, 4.5f, 464.4f, 5.76f}, {"Gameplay_CH_W85_pod", 316.1f, 7.0f, 601.2f, 1.92f},
        {"Gameplay_US_M2_vehicle", 320.9f, 7.0f, 579.8f, 5.59f}, {"Gameplay_CH_W85_pod", 210.9f, 6.9f, 682.0f, 2.09f},
    };
    static const GunSpot kHarborEdge[] = {
        {"Gameplay_US_M2_vehicle", 536.7f, 0.0f, 738.4f, 3.67f}, {"Gameplay_US_M2_vehicle", 551.8f, 0.0f, 574.6f, 5.76f},
        {"Gameplay_US_M2_vehicle", 560.5f, 0.0f, 595.0f, 3.84f}, {"Gameplay_US_M2_vehicle", 461.5f, 0.0f, 562.5f, 0.70f},
        {"Gameplay_US_M2_vehicle", 465.6f, 0.0f, 594.5f, 3.49f}, {"Gameplay_US_M2_vehicle", 460.4f, 0.0f, 499.1f, 0.35f},
        {"Gameplay_US_M2_vehicle", 461.1f, 0.0f, 474.8f, 3.14f}, {"Gameplay_US_M2_vehicle", 423.0f, 6.0f, 434.7f, 0.52f},
    };
    static const GunSpot kHonor[] = {
        {"Gameplay_Stinger_launcher", 219.3f, 31.3f, 714.6f, 2.44f}, {"Gameplay_CH_W85_pod", 337.2f, 13.9f, 572.3f, 5.24f},
        {"Gameplay_US_M2_vehicle", 357.5f, 13.5f, 562.5f, 2.62f}, {"Gameplay_CH_W85_pod", 613.3f, 5.5f, 535.2f, 5.06f},
        {"Gameplay_US_M2_vehicle", 614.4f, 5.5f, 551.9f, 2.97f}, {"Gameplay_CH_W85_pod", 518.2f, 21.2f, 349.9f, 5.93f},
        {"Gameplay_US_M2_vehicle", 554.8f, 21.2f, 320.7f, 2.44f}, {"Gameplay_CH_W85_pod", 698.5f, 21.4f, 214.3f, 5.59f},
    };
    static const GunSpot kLittleBigEye[] = {
        {"Gameplay_US_M2_vehicle", 377.2f, 18.3f, 139.0f, 0.52f}, {"Gameplay_CH_W85_pod", 280.3f, 17.1f, 302.7f, 2.44f},
        {"Gameplay_US_M2_vehicle", 258.2f, 17.1f, 330.5f, 0.35f}, {"Gameplay_CH_W85_pod", 693.8f, 16.7f, 810.9f, 4.19f},
        {"Gameplay_US_M2_vehicle", 684.2f, 16.9f, 824.7f, 0.70f}, {"Gameplay_CH_W85_pod", 857.4f, 34.1f, 919.1f, 3.67f},
    };
    static const GunSpot kMissileCrisis[] = {
        {"Gameplay_CH_W85_pod", 247.6f, 71.4f, 715.9f, 2.09f}, {"Gameplay_CH_W85_pod", 391.4f, 89.5f, 606.2f, 5.41f},
        {"Gameplay_CH_W85_pod", 407.3f, 92.4f, 579.9f, 1.92f}, {"Gameplay_CH_W85_pod", 561.1f, 108.3f, 361.2f, 5.59f},
        {"Gameplay_CH_W85_pod", 548.5f, 108.1f, 368.4f, 0.87f}, {"Gameplay_CH_W85_pod", 725.5f, 128.0f, 213.8f, 5.24f},
        {"Gameplay_CH_W85_pod", 878.2f, 119.7f, 380.8f, 5.41f},
    };
    static const GunSpot kColdFront[] = {
        {"Gameplay_Stinger_launcher", 833.7f, 33.5f, 422.9f, 5.41f}, {"Gameplay_US_M2_vehicle", 521.2f, 7.3f, 358.1f, 1.40f},
        {"Gameplay_US_M2_vehicle", 510.5f, 6.9f, 386.5f, 6.11f}, {"Gameplay_US_M2_vehicle", 211.6f, 24.4f, 397.2f, 1.57f},
        {"Gameplay_US_M2_vehicle", 232.4f, 24.2f, 393.3f, 0.17f}, {"Gameplay_US_M2_vehicle", 359.7f, 22.3f, 642.0f, 1.22f},
        {"Gameplay_US_M2_vehicle", 368.1f, 22.0f, 633.0f, 0.00f}, {"Gameplay_US_M2_vehicle", 330.4f, 3.1f, 947.9f, 2.62f},
    };
    static const GunSpot kRussianBorder[] = {
        {"Gameplay_US_M2_vehicle", 212.7f, -13.9f, 702.0f, 2.09f}, {"Gameplay_CH_W85_pod", 389.6f, 0.9f, 542.7f, 5.24f},
        {"Gameplay_US_M2_vehicle", 402.6f, 0.6f, 533.9f, 1.92f}, {"US_ATGM_Stationary", 528.8f, 0.1f, 527.9f, 5.24f},
        {"MK19_Pod", 499.0f, 0.8f, 532.0f, 1.57f}, {"Gameplay_CH_W85_pod", 665.1f, 1.0f, 410.6f, 5.24f},
        {"Gameplay_US_M2_vehicle", 667.7f, 1.5f, 427.8f, 1.40f}, {"Gameplay_CH_W85_pod", 771.8f, -16.7f, 409.6f, 5.24f},
    };
    static const GunSpot kSpecialOp[] = {
        {"Gameplay_CH_W85_pod", 448.7f, 23.7f, 424.7f, 5.59f}, {"Gameplay_US_M2_vehicle", 421.2f, 23.8f, 434.9f, 2.62f},
        {"Gameplay_CH_W85_pod", 383.8f, 39.9f, 312.5f, 6.11f}, {"Gameplay_US_M2_vehicle", 406.4f, 39.8f, 311.9f, 2.09f},
        {"Gameplay_CH_W85_pod", 451.1f, 39.8f, 183.4f, 0.17f}, {"Gameplay_US_M2_vehicle", 445.3f, 39.8f, 215.4f, 1.40f},
        {"Gameplay_CH_W85_pod", 524.4f, 39.9f, 211.0f, 6.11f},
    };
    static const GunSpot kTheBlackGold[] = {
        {"Gameplay_Stinger_launcher", 743.7f, 4.6f, 294.0f, 2.09f}, {"Gameplay_US_M2_vehicle", 750.5f, 4.7f, 141.0f, 0.00f},
        {"Gameplay_US_M2_vehicle", 750.5f, 4.5f, 160.0f, 1.75f}, {"Gameplay_US_M2_vehicle", 853.0f, 5.2f, 190.5f, 5.41f},
        {"Gameplay_US_M2_vehicle", 820.2f, 4.5f, 206.7f, 2.27f}, {"Gameplay_US_M2_vehicle", 931.1f, 19.3f, 209.6f, 4.89f},
        {"Gameplay_US_M2_vehicle", 907.4f, 17.8f, 213.1f, 3.32f}, {"Gameplay_US_M2_vehicle", 905.8f, 11.7f, 142.6f, 5.41f},
    };
    static const GunSpot kTheNest[] = {
        {"Gameplay_Stinger_launcher", 179.0f, 26.8f, 484.2f, 1.57f}, {"Gameplay_AC_Kord_pod", 416.4f, 29.0f, 520.9f, 3.84f},
        {"Gameplay_AC_Kord_pod", 419.5f, 29.5f, 544.0f, 1.75f}, {"Gameplay_AC_Kord_pod", 494.9f, 24.8f, 653.4f, 5.41f},
        {"Gameplay_AC_Kord_pod", 482.5f, 24.8f, 651.3f, 0.52f}, {"Gameplay_AC_Kord_pod", 608.1f, 26.1f, 537.6f, 4.54f},
        {"Gameplay_AC_Kord_pod", 601.9f, 25.4f, 555.2f, 2.09f}, {"Gameplay_AC_Kord_pod", 810.9f, 30.6f, 460.4f, 4.89f},
    };
    static const std::span<const GunSpot> kAll[] = {kBackstab, kDeadlyPass, kBridgeTooFar, kDammage, kHarborEdge, kHonor, kLittleBigEye,
                                                    kMissileCrisis, kColdFront, kRussianBorder, kSpecialOp, kTheBlackGold, kTheNest};
    return level >= 0 && size_t(level) < std::size(kAll) ? kAll[level] : std::span<const GunSpot>{};
}
// Capture the Flag's: the game loads fewer kinds for it, and no aircraft.
std::span<const VehicleSpot> CtfVehicles(int level) {
    static const VehicleSpot k0[] = {
        {"Gameplay_BMP2", 0}, {"Gameplay_AC_Pickup", 0}, {"Gameplay_AC_Sedan", 0}, {"Gameplay_US_M6_TEM", 1},
        {"Gameplay_US_M6_TEM", 1},
    };
    static const VehicleSpot k1[] = {
        {"Gameplay_2S25", 0}, {"Gameplay_AC_Otokar", 0}, {"Gameplay_AC_Pickup", 0}, {"Gameplay_US_Abrams_TEM", 1},
        {"US_Humvee_Vehicle", 1}, {"US_Humvee_Vehicle", 1},
    };
    static const VehicleSpot k2[] = {
        {"CH_FAV_Vehicle", 0}, {"CH_FAV_Vehicle", 0}, {"US_Humvee_Vehicle", 1}, {"US_Humvee_Vehicle", 1},
    };
    static const VehicleSpot k3[] = {
        {"Gameplay_PBL", 0, 421, 699}, {"Gameplay_Stinger_Vehicle", 1, 441, 561},
    };
    static const VehicleSpot k4[] = {
        {"Gameplay_CH_T98", 0}, {"Gamplay_CH_BMD3", 0}, {"CH_FAV_Vehicle", 0}, {"Gameplay_US_Abrams_TEM", 1},
        {"Gameplay_US_M6_TEM", 1}, {"US_Humvee_Vehicle", 1},
    };
    static const VehicleSpot k5[] = {
        {"Gameplay_PBL", 0, 579, 439}, {"Gameplay_Stinger_Vehicle", 1, 379, 523},
    };
    static const VehicleSpot k6[] = {
        {"CH_FAV_Vehicle", 0}, {"CH_FAV_Vehicle", 0}, {"Gameplay_US_DPV", 1}, {"Gameplay_US_DPV", 1},
    };
    static const VehicleSpot k7[] = {
        {"Gamplay_CH_BMD3", 0}, {"CH_FAV_Vehicle", 0}, {"Gameplay_AC_Pickup", 0}, {"Gameplay_strf90", 1},
        {"EU_Mowag_Vehicle", 1}, {"EU_Mowag_Vehicle", 1},
    };
    static const VehicleSpot k8[] = {
        {"Gamplay_CH_BMD3", 0}, {"Gamplay_CH_BMD3", 0}, {"Gameplay_strf90", 1}, {"Gameplay_strf90", 1},
    };
    static const VehicleSpot k9[] = {
        {"CH_FAV_Vehicle", 0}, {"Gameplay_AC_Pickup", 0}, {"EU_Mowag_Vehicle", 1}, {"EU_Mowag_Vehicle", 1},
    };
    static const VehicleSpot k10[] = {
        {"Gameplay_AC_Pickup", 0}, {"Gameplay_AC_Sedan", 0}, {"Gameplay_AC_Pickup", 1}, {"Gameplay_AC_Sedan", 1},
    };
    static const VehicleSpot k11[] = {
        {"Gameplay_PBL", 0, 915, 439}, {"Gameplay_Stinger_Vehicle", 1, 639, 311},
    };
    static const VehicleSpot k12[] = {
        {"Gameplay_AC_Otokar", 0}, {"Gameplay_AC_Otokar", 0}, {"US_Humvee_Vehicle", 1}, {"US_Humvee_Vehicle", 1},
    };
    static const std::span<const VehicleSpot> kAll[] = {k0, k1, k2, k3, k4, k5, k6, k7, k8, k9, k10, k11, k12};
    return level >= 0 && size_t(level) < std::size(kAll) ? kAll[level] : std::span<const VehicleSpot>{};
}
std::span<const VehicleSpot> VehicleSpots(int level) {
    static const VehicleSpot kBackStab[] = {
        {"Gameplay_AC_Hind", 0, 307.4f, 888.5f}, {"Gameplay_BMP2", 0, 329.0f, 881.8f}, {"Gameplay_AC_Otokar", 0},
        {"Gameplay_AC_Pickup", 0},  {"Gameplay_AC_Sedan", 0},
        {"Gameplay_US_Abrams_TEM", 1, 858.3f, 198.4f}, {"Gameplay_US_M6_TEM", 1}, {"US_Humvee_Vehicle", 1, 867.6f, 213.8f},
        {"US_Humvee_Vehicle", 1},
    };
    static const VehicleSpot kDeadlyPass[] = {
        {"Gameplay_AC_Hind", 0}, {"Gameplay_2S25", 0}, {"Gamplay_AC_Shilka", 0}, {"Gameplay_AC_Otokar", 0},
        {"US_Apache_Vehicle", 1}, {"Gameplay_US_Abrams_TEM", 1}, {"Gameplay_US_M6_TEM", 1}, {"Gameplay_US_DPV", 1},
        {"Gameplay_US_DPV", 1},
    };
    static const VehicleSpot kBridgeTooFar[] = {
        {"Gameplay_CH_WZ_9", 0}, {"Gameplay_CH_T98", 0}, {"CH_FAV_Vehicle", 0}, {"CH_FAV_Vehicle", 0},
        {"US_Apache_Vehicle", 1, 220.4f, 638.3f}, {"Gameplay_US_Abrams_TEM", 1}, {"US_Humvee_Vehicle", 1},
        {"US_Humvee_Vehicle", 1},
    };
    static const VehicleSpot kDammage[] = {
        {"Gamplay_CH_BMD3", 0}, {"CH_FAV_Vehicle", 0}, {"CH_FAV_Vehicle", 0}, {"Gameplay_AC_Pickup", 0},
        {"Gameplay_USA_LAV_TEM", 1, 567.9f, 486.9f}, {"US_Humvee_Vehicle", 1}, {"US_Humvee_Vehicle", 1},
        {"Gameplay_Stinger_Vehicle", 1, 441, 561}, {"Gameplay_Stinger_Vehicle", 1, 639, 707},
    };
    static const VehicleSpot kHarborEdge[] = {
        {"Gameplay_CH_T98", 0}, {"Gamplay_CH_BMD3", 0}, {"CH_FAV_Vehicle", 0}, {"CH_FAV_Vehicle", 0},
        {"Gameplay_US_Abrams_TEM", 1}, {"Gameplay_USA_LAV_TEM", 1}, {"US_Humvee_Vehicle", 1}, {"US_Humvee_Vehicle", 1},
    };
    static const VehicleSpot kHonor[] = {
        {"Gamplay_CH_BMD3", 0, 658.1f, 183.9f}, {"CH_FAV_Vehicle", 0, 654.5f, 191.2f}, {"CH_FAV_Vehicle", 0},
        {"Gameplay_PBL", 0, 517, 415},
        {"US_Littlebird_Vehicle", 1, 215.0f, 700.0f}, {"US_Humvee_Vehicle", 1, 284.2f, 740.7f}, {"US_Humvee_Vehicle", 1},
        {"Gameplay_Stinger_Vehicle", 1, 379, 523},
    };
    static const VehicleSpot kLittleBigEye[] = {
        {"Gamplay_CH_BMD3", 0}, {"CH_FAV_Vehicle", 0}, {"CH_FAV_Vehicle", 0},
        {"Gameplay_USA_LAV_TEM", 1, 396.9f, 98.6f}, {"Gameplay_US_DPV", 1}, {"Gameplay_US_DPV", 1},
    };
    static const VehicleSpot kMissileCrisis[] = {
        {"Gameplay_CH_T98", 0, 847.9f, 435.4f}, {"Gameplay_CH_BK_1990", 0}, {"CH_FAV_Vehicle", 0}, {"CH_FAV_Vehicle", 0},
        {"Gameplay_EU_Leopard_TEM", 1}, {"EU_Mowag_Vehicle", 1}, {"EU_Mowag_Vehicle", 1},
    };
    static const VehicleSpot kColdFront[] = {
        {"Gameplay_CH_WZ_9", 0}, {"Gameplay_CH_T98", 0, 355.0f, 899.0f}, {"Gamplay_CH_BMD3", 0}, {"CH_FAV_Vehicle", 0},
        {"CH_FAV_Vehicle", 0},
        {"Gameplay_EU_Leopard_TEM", 1, 867.0f, 422.0f}, {"Gameplay_EU_M6_TEM", 1, 880.3f, 389.6f},
        {"EU_Mowag_Vehicle", 1, 846.5f, 442.6f}, {"EU_Mowag_Vehicle", 1},
    };
    static const VehicleSpot kRussianBorder[] = {
        {"Gameplay_CH_T98", 0}, {"CH_FAV_Vehicle", 0}, {"CH_FAV_Vehicle", 0},
        {"EA_Tiger_Vehicle", 1}, {"Gameplay_EU_T_90_TEM", 1}, {"Gameplay_EU_M6_TEM", 1}, {"EU_Mowag_Vehicle", 1},
        {"EU_Mowag_Vehicle", 1},
    };
    static const VehicleSpot kSpecialOp[] = {
        {"Gameplay_CH_WZ_9", 0}, {"CH_FAV_Vehicle", 0}, {"CH_FAV_Vehicle", 0},
        {"US_Blackhawk", 1}, {"US_Littlebird_Vehicle", 1}, {"US_Humvee_Vehicle", 1}, {"US_Humvee_Vehicle", 1},
        {"Gameplay_Stinger_Vehicle", 1, 435, 639}, {"Gameplay_Stinger_Vehicle", 1, 471, 683},
    };
    static const VehicleSpot kTheBlackGold[] = {
        {"Gameplay_AC_Hind", 0}, {"Gameplay_PBL", 0, 915, 439}, {"Gameplay_PBL", 0, 957, 435},
        {"US_Blackhawk", 1, 745.3f, 266.3f}, {"US_Littlebird_Vehicle", 1, 762.1f, 277.0f},
        {"Gameplay_Stinger_Vehicle", 1, 753, 379}, {"Gameplay_Stinger_Vehicle", 1, 639, 311},
    };
    static const VehicleSpot kTheNest[] = {
        {"Gameplay_AC_Hind", 0}, {"Gameplay_BMP2", 0}, {"Gamplay_AC_Shilka", 0}, {"Gameplay_AC_Otokar", 0},
        {"US_Apache_Vehicle", 1, 169.9f, 401.1f}, {"Gameplay_US_M6_TEM", 1}, {"US_Humvee_Vehicle", 1},
        {"US_Humvee_Vehicle", 1},
    };
    switch (level) {
    case 0: return kBackStab;
    case 1: return kDeadlyPass;
    case 2: return kBridgeTooFar;
    case 3: return kDammage;
    case 4: return kHarborEdge;
    case 5: return kHonor;
    case 6: return kLittleBigEye;
    case 7: return kMissileCrisis;
    case 8: return kColdFront;
    case 9: return kRussianBorder;
    case 10: return kSpecialOp;
    case 11: return kTheBlackGold;
    case 12: return kTheNest;
    default: return {};
    }
}

// Where a boat can lie close to a shore that can be walked to from the flags: the place to stand, the boat's middle and
// its heading. Found from the level's terrain and buildings.
struct Landing {
    Vec3 foot;
    float x, z, yaw;
};
std::span<const Landing> Landings(int level) {
    static const Landing kDammage[] = {
        {{445.5f, 3.12f, 563.5f}, 441, 561, 2.7f}, {{643.5f, 0.48f, 704.5f}, 639, 707, 0.4f}, {{348.5f, 0, 679.5f}, 349, 671, 1.6f},
        {{416.5f, 0.26f, 701.5f}, 421, 699, 0},    {{149.5f, 0, 665.5f}, 147, 659, 2.0f},
    };
    static const Landing kHonor[] = {
        {{379.5f, 0.85f, 527.5f}, 379, 523, 2.0f},   {{432.5f, -0.16f, 533.5f}, 435, 529, 1.2f}, {{593.5f, 0.28f, 549.5f}, 593, 543, 1.6f},
        {{545.5f, -0.25f, 555.5f}, 543, 549, 1.6f},  {{519.5f, -0.34f, 410.5f}, 517, 415, 1.2f}, {{581.5f, -0.45f, 434.5f}, 579, 439, 1.2f},
        {{454.5f, 0.38f, 358.5f}, 457, 363, 1.6f},
    };
    static const Landing kSpecialOp[] = {
        {{433.5f, -0.13f, 634.5f}, 435, 639, 1.6f}, {{471.5f, -0.26f, 676.5f}, 471, 683, 1.6f}, {{516.5f, -0.95f, 666.5f}, 517, 673, 1.6f},
        {{332.5f, -1, 646.5f}, 333, 653, 2.0f},     {{574.5f, -1, 654.5f}, 579, 661, 1.6f},
    };
    static const Landing kTheBlackGold[] = {
        {{759.5f, 0.53f, 376.5f}, 753, 379, 0.4f}, {{641.5f, 0.48f, 306.5f}, 639, 311, 1.2f}, {{839.5f, 0.76f, 410.5f}, 835, 415, 0.8f},
        {{912.5f, 0.38f, 434.5f}, 915, 439, 1.6f}, {{957.5f, 1.01f, 428.5f}, 957, 435, 1.6f}, {{604.5f, 0.28f, 280.5f}, 605, 287, 1.6f},
    };
    switch (level) {
    case 3: return kDammage;
    case 5: return kHonor;
    case 10: return kSpecialOp;
    case 11: return kTheBlackGold;
    default: return {};
    }
}

struct Seat {
    int part = -1;     // the ComponentGhost whose subtree holds it
    uint8_t index = 0;  // the seat's place in that subtree
    bool open = false;  // a soldier's own seat (he aims his own gun), not a vehicle's controls
    uint32_t entry = 0;  // the client's seat component
    Ghost* sim = nullptr;  // what a soldier in it is attached to
    int rider = -1;    // the player's slot
    int coming = -1;   // a bot on his way to ride in it
    bool gun = false;  // a gunner's seat: a gun of its own turns with it
    std::vector<uint32_t> walk;  // the components of its part, in the order the client reads their data
    struct Joint {
        uint32_t c = 0;
        int axis = 1;             // turns about its parent's x (elevation), y (traverse) or z (the barrels' spin)
        float lo = -3.1415927f, hi = 3.1415927f;  // how far it turns, radians
        float angle = 0, rate = 0;
    };
    std::vector<Joint> joints;
    uint32_t mesh = 0, weapon = 0;  // its part's root; its gun (the first, if it has more)
    std::vector<uint32_t> guns;     // all its guns
    bool firing = false;
    double next_round = 0;          // a gun that counts its rounds: when the next goes
    float yaw = 0, pitch = 0;    // where its gun points in its part's frame: to the left and up are more than 0
    int shots = 0, burst = 0;    // rounds fired: the client replays the difference
    double next_shot = 0, next_look = 0;
    int target = -1;             // the player its gunner is shooting at
    int missile = -1;            // the missile it fires, for the server to fly; -1: a gun
    bool seeks = false;          // a missile that follows aircraft
    bool placed = false;         // an open seat: where the client sits a soldier in it, across and along the vehicle
    float side = 0, fore = 0, high = 0;
    bool turned = false;         // and its frame's rows, in the vehicle's (left, up, ahead)
    Vec3 rows[3];
};
struct Vehicle {
    std::string record;
    int templ = -1, team = 0;
    std::vector<Seat> seats;
    uint32_t obj = 0;  // the client's vehicle
    int type = 0;      // VehicleType: 3 tracked APC, 4 tank, 5 light 4x4, 6 wheeled APC, 8 car, 9-0xB helicopter, 0xC boat, 0xD fixed gun
    int claimed = -1;  // the bot on its way to drive it
    float speed = 0, rest = 0.6f;  // forward, m/s; how high the body rests above the ground
    double stuck_since = 0, reverse_until = 0;
    Vec3 home;            // where it is made, and made again
    float home_yaw = 0, fall = 0;  // fall: m/s down, an empty aircraft coming down
    double wreck_until = 0, respawn_at = 0, empty_since = 0;
    bool gone = false;    // its ghosts destroyed, waiting to be made again
    double wait_until = 0;  // its driver waiting for riders
    double taken_at = 0;    // when a bot last got in to drive, and where it stood then
    Vec3 taken_from;
    double shunned_until = 0;  // bots leave it alone: the last one couldn't get it anywhere
    bool ledge = false;        // stopped short of an edge: it turns where it stands
    bool wedged = false;       // and there was no way for it at all from where it is
    // a helicopter's flight
    Vec3 vel;              // m/s
    Vec3 paced, pace;      // while the player drives it: where it was, and how it moves
    float rotor = 0;       // how fast the blades turn, 0..1 of full power
    float ground = -1e9f;  // the top of what is under it, the water if that is higher
    float blades = 0;      // the main rotor's angle
    int flight = 0;        // 0 on the ground, 1 a bot pilot spinning up, 2 in the air
    float orbit = 0;       // where it is on its circle round a flag
    std::vector<Vec3> pods;  // its rocket pods, from its middle: x to its left, y up, z ahead
    std::vector<int> pod_shots;  // rockets each pod has fired: the client replays the difference
    int rocket_templ = -1, pod = 0;
    double next_rocket = 0;
    Vec3 stand;            // a fixed gun: where its gunner gets on and off
    double busy_at = 0;    // when its gunner last had someone to shoot at
    int prey = -1;         // the player it is after
    double next_hunt = 0, prey_seen = -100;
    Vec3 prey_was, prey_vel;  // where the prey was at the last look, and how it moves
    double prey_was_at = 0;
    Vec3 run_to;           // after a pass over its prey: out to here before it turns back
    double run_until = 0;
    // a boat's voyage
    int landing = -1;         // the landing it is making for
    int voyage_flag = -1;     // the flag its crew goes ashore there for
    bool ashore = false;      // they get out there; else it only passes by
    uint32_t cut_off = 0;     // landings it found no way to, by bit
    double patrol_until = 0;  // 0: not on patrol yet
    double sailing_since = 0;  // when the bot at the wheel took it
    double leg_until = 0;     // when it gives up on this landing
    int shots = 0;        // rounds the driver's gun has fired: the client replays the difference
    bool human = false;   // the player has driven it: its gun's count is the client's
    int burst = 0;
    double next_shot = 0;
    Vec3 pos;
    float yaw = 0, pitch = 0, roll = 0, health = 100;  // in radians
    Ghost* ghost = nullptr;
    std::vector<Ghost*> parts;  // the ComponentGhosts that carry its motion; the first is the root's
    bool built = false;
};
// What the client builds for a vehicle template: which of its components need a ComponentGhost (by their place in the
// tree, root first), and the classes the root's motion data walks through, in order.
struct VehicleTree {
    bool ok = false;
    std::vector<uint8_t> units;
    std::vector<uint32_t> walk;  // component vtables
    std::vector<bool> tracks;    // a track wheel that sends wheel data
    int seats = 0;
};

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
    Nav nav, sea;  // on foot and on wheels; by boat
    uint16_t port = 0;
    bool over = false;  // the player has left
    int menu_kit = -1;  // the kit last picked in the kit menu

    bool Start() {
        static int last = -1;
        level_ = last = NextLevel(last), ctf_ = game::g_bots_mode == 1;
        LOGI("bots: the match is on %s%s", kLevels[level_].name, ctf_ ? ", Capture the Flag" : "");
        link.on_connected = [this] { link.Event(9); };
        link.on_closed = [this](const std::string& why) {
            LOGI("bots: connection closed, %s", why.c_str());
            running_ = false;
        };
        link.on_control = [this](int v) { Control(v); };
        sea.solid = [this](const Vec3& a, const Vec3& b, Vec3& at) {
            Guest::Hit h = guest.Ray(a, b, 1 | 2);
            if (h.hit) at = h.at;
            return h.hit;
        };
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
                    if (flags_[i].Start() && flags_[i].name == name && flags_[i].owner == me.team) me.spawn_flag = int(i), me.wants_spawn = true;
                break;
            }
            case 0x16:
                if (me.Alive()) Kill(me, nullptr, {});
                break;
        }
    }

    // ---- bullets

    void Bullet(uint32_t bullet, uint32_t contact) {
        if (bullet && contact && running_) {  // a vehicle hit: the bullet names it (its object + 4)
            uint32_t e = R32(contact + 0x28), owner = R32(bullet + 0x30);
            Player* shooter = nullptr;
            for (Player& p : players_)
                if (uint32_t s = SoldierOf(p); s && owner && R32(owner + 8) == R32(s + 0x110)) shooter = &p;
            if (const VehicleGun* g = shooter ? GunInHand(*shooter) : nullptr) {
                Vec3 at{RF(contact), RF(contact + 4), RF(contact + 8)};
                bool fresh = bullet != last_shell_ || Now() - last_shell_at_ > 0.5;
                if (fresh && g->blast > 0) Explode(at, g->blast, g->soldier > 0 ? g->soldier : 110, shooter->slot);
                last_shell_ = bullet, last_shell_at_ = Now();
                for (auto& owned : vehicles_)
                    if (owned->obj && e == owned->obj + 4 && owned->health > 0 && owned.get() != shooter->body->vehicle && g->blast == 0)
                        HurtVehicle(*owned, Armoured(owned->type) ? g->armour : Aircraft(owned->type) && (g == &Minigun() || g == &HeavyMG()) ? 2 * BulletDamage(owned->type) : g->light, shooter);
                bullet_ = bullet, bullet_at_ = at;
                return;
            }
            for (auto& owned : vehicles_)
                if (owned->obj && e == owned->obj + 4 && owned->health > 0) {
                    Player* by = nullptr;
                    for (Player& p : players_)
                        if (uint32_t s = SoldierOf(p); s && owner && R32(owner + 8) == R32(s + 0x110)) by = &p;
                    if (by && owned.get() != by->body->vehicle) HurtVehicle(*owned, BulletDamage(owned->type), by);
                }
        }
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
        if (const VehicleGun* g = GunInHand(*from)) {
            if (g->soldier > 0 && g->blast == 0) {  // a shell's blast has done it
                Vec3 d = to->body->pos - from->body->pos;
                Hurt(*to, from, g->soldier * (to->bot ? 1.f : 0.6f), d * (1 / std::max(0.1f, d.Length())));
            }
            return;
        }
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
    // A shot the client leaves to the server to fly (its missiles and rockets): the player's rockets, from a helicopter he
    // flies, are launched here; his other weapons are noticed by the ammunition they use. The matrix is the pod's, its
    // translation where the rocket starts; the velocity says which way.
    void ClientRocket(uint32_t matrix, uint32_t velocity) {
        if (!running_ || !matrix || players_.empty() || !players_[0].Alive() || ride_ != kDriving) return;
        Player& me = players_[0];
        Vehicle* v = me.body->vehicle;
        bool fixed = v && Fixed(v->type) && v->seats[0].missile >= 0 && !v->seats[0].seeks;
        if (!v || me.body->seat != 0 || (!fixed && (!Aircraft(v->type) || v->rocket_templ < 0))) return;
        Vec3 from{RF(matrix + 0x30), RF(matrix + 0x34), RF(matrix + 0x38)};
        Vec3 pivot = v->pos + Vec3{0, fixed ? kGunLift + 1.4f : 0.f, 0};
        if ((from - pivot).Length() > (fixed ? 4 : 15)) return;  // another helicopter's pod, a bot's shot shown
        for (const auto& gun : vehicles_)  // nor a launcher on the ground he flies over
            if (!fixed && Fixed(gun->type) && !gun->gone && !gun->seats.empty() && gun->seats[0].missile >= 0 &&
                (from - gun->pos - Vec3{0, kGunLift + 1.4f, 0}).Length() < 4) return;
        Vec3 dir = velocity ? Vec3{RF(velocity), RF(velocity + 4), RF(velocity + 8)} : Vec3{};
        if (!(dir.Length() > 1)) dir = {RF(matrix + 0x20), RF(matrix + 0x24), RF(matrix + 0x28)};
        dir = dir * (1 / std::max(0.001f, dir.Length()));
        if (fixed) {
            FireMissile(me, v->seats[0], from + dir * 1.5f, dir);
            return;
        }
        Pods pods = PodsOf(v->record);
        Launch(kMissile, v->rocket_templ, me.slot, from + dir * 5, dir * 200, pods.damage, pods.radius, 0);
    }
    // A bullet ignores only its shooter's own body (1DA408: the entity is not bullet+0x34 = soldier+0xC). A soldier in an
    // open seat shoots from inside his vehicle, so his rounds pass through it and through those who sit in it.
    bool SeatPass(uint32_t self, uint32_t entity) const {
        for (const auto& [shooter, through] : seat_pass_)
            if (shooter == self && through == entity) return true;
        return false;
    }
    // The aim goes over the wire in steps of three degrees, too coarse to hit anything with. Here the game is told the rest.
    void ExactAim(uint32_t angles, uint32_t buffer) {
        if (!running_) return;
        for (Player& p : players_) {
            uint32_t s = p.bot && p.Alive() ? SoldierOf(p) : 0;
            if (!s) continue;
            for (uint32_t at = R32(s + 0x158); at < R32(s + 0x15C); at += 4)
                if (buffer - R32(R32(at) + 8) < 0x40) {
                    WF(angles, AimYaw(*p.body)), WF(angles + 4, AimPitch(*p.body));
                    return;
                }
        }
    }

private:
    void Control(int v) {
        LOGI("bots: client progress %d", v);
        if (v == 1) {
            BitWriter w;
            w.U(uint32_t(level_), 8), w.Str(ctf_ ? "capturetheflag" : "conquest");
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

    // the marker on the map to start from
    void MakeStart(Flag& f, size_t i) {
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
    }

    // ---- Capture the Flag

    // flags_ in this mode: three places to start from for side 1, three for side 0, the flags of sides 0 and 1, their stands
    static constexpr size_t kBannerAt = 6, kStandAt = 8;
    static constexpr int kCaptureLimit = 5;
    static constexpr float kRoundTime = 15 * 60, kLiesFor = 30, kTouch = 2.5f;
    enum Icon { kIconPole = 14, kIconDropped = 12, kIconTaken = 13, kSignDropped = 60, kSignTaken = 63 };
    // the game's own messages, by the hash of their names; %1 is a player's name
    enum Text : uint32_t {
        kSomeoneTook = 0x9E595C93, kSomeoneDropped = 0xA5C9BA2D, kSomeoneReturned = 0x4A6B583D, kSomeoneCaptured = 0x30924D0C,
        kYouTook = 0xCEFDA41A, kEnemyHasIt = 0x1592DD43, kYoursReturned = 0xCD14FF95, kTheirsReturned = 0x0358E239,
        kYouReturned = 0x6A588C6B, kYouCaptured = 0xC7E9641A
    };
    // and its announcer's lines in this mode, from the side of who hears them
    enum Line { kOursTaken = 0, kOneDropped = 1, kOursReturned = 2, kOursCaptured = 3, kTheirsTaken = 4, kTheirsCaptured = 5 };

    void Tell(Text text, const std::string* name, int category) {
        BitWriter w;
        w.U(uint32_t(category), 2), w.B(true), w.U(text, 32), w.U(name ? 1 : 0, 3);
        if (name) w.U(1, 2), w.Str(*name);
        w.Unorm(5.f / 7200, 16), w.Unorm(0, 8);
        link.Event(5, w);
    }
    void Announce(Line line) {
        BitWriter w;
        w.U(line, 8), w.U(uint32_t(players_[0].team), 2), w.B(true);
        link.Event(6, w);
    }

    Flag& Banner(int team) { return flags_[kBannerAt + size_t(team)]; }
    bool Carries(const Player& p) const { return ctf_ && flags_[kBannerAt + size_t(p.team ^ 1)].carrier == p.slot; }

    int PickupTemplate(std::string_view name) {
        uint32_t list = R32(0x45C474), hash = ResHash(name);
        uint32_t begin = list ? R32(list + 0x28) : 0, end = list ? R32(list + 0x2C) : 0;
        for (uint32_t i = 0; begin + 4 * i < end && i < 256; i++) {
            uint32_t e = R32(begin + 4 * i);
            if (e && R32(e) && R32(e + 0xC) == i && R32(e + 8) == hash) return int(i);
        }
        LOGE("bots: no pickup %s", std::string(name).c_str());
        return -1;
    }

    void BuildCtf() {
        flags_.resize(kStandAt + 2);
        for (int t = 0; t < 2; t++) {
            const CtfSide& side = kCtf[level_][t];
            for (size_t k = 0; k < 3; k++) {
                size_t i = size_t(t ^ 1) * 3 + k;
                Flag& f = flags_[i];
                f.kind = Flag::kStart, f.name = side.start[k].name, f.home = f.owner = t, f.base = true;
                f.pos = guest.Ground(side.start[k].pos);
                MakeStart(f, i);
            }
            Flag &f = Banner(t), &stand = flags_[kStandAt + size_t(t)];
            stand.kind = Flag::kStand, stand.name = SideName(t) + " stand", stand.home = stand.owner = t, stand.base = true;
            stand.pos = guest.Ground(side.stand);
            f.kind = Flag::kBanner, f.name = SideName(t) + " flag", f.home = f.owner = t;
            f.pos = stand.pos;
            LOGI("bots: %s at %.1f %.2f %.1f", f.name.c_str(), f.pos.x, f.pos.y, f.pos.z);
            std::string tag = sides_[t];
            for (char& c : tag) c = char(std::toupper(static_cast<unsigned char>(c)));
            if (int templ = PickupTemplate("Objects/Pickup/modifiers.god:Modifiers"); templ >= 0)
                stand.ghost = Make(kPickup, 2, nullptr, [&stand](BitWriter& w, uint32_t m) {
                    w.B(true), w.U(3, 4);  // of the shapes it comes in, the base for a flag
                    w.B(m & 2);
                    if (m & 2) EulerQ(w, 0, 0, 0), w.Pos(stand.pos), w.U(0, 10), w.U(0, 2);
                }, templ);
            int templ = PickupTemplate("Objects/Misc_Objects/CTF/CTF_" + tag + ".god:CTF_" + tag);
            if (templ < 0) continue;
            f.ghost = Make(kPickup, 2, nullptr, [this, &f](BitWriter& w, uint32_t m) {
                w.B(false);
                w.B(m & 2);
                if (!(m & 2)) return;
                EulerQ(w, 0, 0, 0), w.Pos(f.pos), w.U(0, 10);
                w.U(f.carrier >= 0 ? 1 : 0, 2);  // on a soldier's back, or standing by itself
                if (f.carrier >= 0) w.U(link.Ref(players_[size_t(f.carrier)].body->ghost), 10);
            }, templ);
            f.ghost->ready = [this, &f](uint32_t m) {
                return f.carrier < 0 || link.Known(players_[size_t(f.carrier)].body->ghost) ? m : 0;
            };
            f.marker = Make(kMapMarker, 7, [](BitWriter& w) { w.U(3, 2); }, [this, &f, t](BitWriter& w, uint32_t m) {
                w.B(m & 1);
                if (m & 1) w.U(f.carrier >= 0 ? kIconTaken : f.away ? kIconDropped : kIconPole, 16);
                w.B(m & 1);
                if (m & 1) w.F32(f.pos.x), w.F32(f.pos.z);
                w.B(m & 2);
                if (m & 2) w.U(uint32_t(t), 2), w.U(3, 2);  // in its side's colour, for everybody to see
                w.B(m & 4);
                if (m & 4) w.U(link.Ref(f.ghost), 10), w.U(0, 10);  // it goes where the flag goes
                w.B(false);
            });
            f.marker->ready = [this, &f](uint32_t m) { return link.Known(f.ghost) ? m : 0; };
            f.icon = Sign(t ? 3 : 1, [&f] { return f.away; }, [&f] { return f.carrier >= 0 ? kSignTaken : kSignDropped; });
        }
        carrying_ = Sign(0, [this] { return Carries(players_[0]); }, [] { return kSignTaken; });
        round_ends_ = Now() + kRoundTime;
        clock_ = Make(kClockLine, 1, [this](BitWriter& w) {
            w.B(false), w.Str(line_ = ScoreLine()), w.U(0, 2);
            w.B(false), w.B(true), Clock(w), w.B(false);
        }, [this](BitWriter& w, uint32_t m) {
            w.B(m & 2);
            if (m & 2) w.B(false), w.Str(line_);
            w.B(m & 1);
            if (m & 1) w.B(true), Clock(w), w.Unorm(1.f / 32, 8), w.B(false), w.B(!round_over_), w.B(false);
        });
    }
    // The captures on both sides of the clock, the player's own on the left as by the flags below the map; the numbers
    // there are the tickets.
    std::string ScoreLine() const {
        int own = players_.empty() ? 0 : players_[0].team;
        return "&&centeralign;" + SideName(own) + " " + std::to_string(captures_[own]) + "    &&timer    " +
               std::to_string(captures_[own ^ 1]) + " " + SideName(own ^ 1);
    }
    void Clock(BitWriter& w) {
        w.Unorm(float(kRoundTime - std::clamp(round_ends_ - Now(), 0., double(kRoundTime))) / 7200, 16), w.Unorm(kRoundTime / 7200, 16);
    }
    // a small picture on the HUD: 1 and 3 are by the flags of side 0 and 1, 0 is by itself
    Ghost* Sign(int place, std::function<bool()> shown, std::function<Icon()> icon) {
        return Make(kHudIcon, 1, [place, icon](BitWriter& w) { w.U(uint32_t(place), 4), w.U(icon(), 16); },
                    [shown, icon](BitWriter& w, uint32_t m) {
                        w.B(m & 1);
                        if (m & 1) w.B(shown());
                        w.B(m & 1);
                        if (m & 1) w.U(icon(), 16);
                    });
    }

    // A flag has changed hands or places: tell the client, and have the bots think again.
    void Moved(Flag& f) {
        if (f.ghost) f.ghost->dirty |= 2;
        if (f.marker) f.marker->dirty |= 1;
        if (f.icon) f.icon->dirty |= 1;
        if (carrying_) carrying_->dirty |= 1;
        f.attacker = f.away ? f.owner ^ 1 : -1;
        double now = Now();
        for (Player& p : players_)
            if (p.bot && p.Alive()) p.mind.flag_until = std::min(p.mind.flag_until, now + Random(0.2f, 1.2f));
    }
    void Score(Player& p, int points) { p.score += points, p.ghost->dirty |= 2 | 8; }

    void TakeFlag(Flag& f, Player& p) {
        f.carrier = p.slot, f.away = true;
        LOGI("bots: ctf %s takes the %s", p.name.c_str(), f.name.c_str());
        Tell(kSomeoneTook, &p.name, 0);
        if (!p.bot) Tell(kYouTook, nullptr, 1);
        bool ours = f.owner == players_[0].team;
        if (ours) Tell(kEnemyHasIt, nullptr, 1);
        Announce(ours ? kOursTaken : kTheirsTaken);
        Moved(f);
    }
    void Home(Flag& f) { f.carrier = -1, f.away = false, f.pos = flags_[kStandAt + size_t(f.owner)].pos; }
    void ReturnFlag(Flag& f, Player* by) {
        Home(f);
        LOGI("bots: ctf %s returned by %s", f.name.c_str(), by ? by->name.c_str() : "nobody");
        bool ours = f.owner == players_[0].team;
        if (by) Score(*by, 10), Tell(kSomeoneReturned, &by->name, 0);
        if (by && !by->bot) Tell(kYouReturned, nullptr, 1);
        else Tell(ours ? kYoursReturned : kTheirsReturned, nullptr, 1);
        if (ours) Announce(kOursReturned);
        Moved(f);
    }
    // Someone dies: the flag he had lies where he fell.
    void Dropped(Player& p, Player* by) {
        Flag& f = Banner(p.team ^ 1);
        if (f.carrier != p.slot) return;
        f.carrier = -1;
        Vec3 at = p.body->pos;
        Guest::Hit h = guest.Ray(at + Vec3{0, 1, 0}, at - Vec3{0, 150, 0}, 1 | 2);
        if (h.hit) at.y = h.at.y;
        f.pos = at;
        f.return_at = Now() + (!h.hit || at.y < nav.water - 1.2f ? 5 : kLiesFor);  // no one gets at it down there
        if (by && by != &p && by->team != p.team) Score(*by, 10);
        LOGI("bots: ctf %s drops the %s at %.1f %.1f %.1f", p.name.c_str(), f.name.c_str(), at.x, at.y, at.z);
        Tell(kSomeoneDropped, &p.name, 0);
        Announce(kOneDropped);
        Moved(f);
    }
    void CaptureFlag(Flag& f, Player& p) {
        captures_[p.team]++, p.captures++, teams_[p.team]->dirty |= 1;
        Score(p, 50);
        for (Player& o : players_)  // whoever saw him home
            if (&o != &p && o.Alive() && o.team == p.team && (o.body->pos - p.body->pos).Flat() < 30) Score(o, 10);
        Home(f);
        LOGI("bots: ctf %s captures the %s, captures %d %d", p.name.c_str(), f.name.c_str(), captures_[0], captures_[1]);
        Tell(kSomeoneCaptured, &p.name, 0);
        if (!p.bot) Tell(kYouCaptured, nullptr, 1);
        Announce(f.owner == players_[0].team ? kOursCaptured : kTheirsCaptured);
        Moved(f);
    }

    void Banners(double now) {
        if (clock_ && now > clock_at_) clock_at_ = now + 20, clock_->dirty |= 1;  // the client's own runs a little fast
        for (int t = 0; t < 2; t++) {
            Flag& f = Banner(t);
            if (f.carrier >= 0) {
                Player& p = players_[size_t(f.carrier)];
                f.pos = PreyAt(p);
                Vec3 d = f.pos - flags_[kStandAt + size_t(p.team)].pos;
                if (!Banner(p.team).away && d.Flat() < (p.body->vehicle ? 7.f : kTouch) && std::fabs(d.y) < 4) CaptureFlag(f, p);
                continue;
            }
            Player* by = nullptr;
            float nearest = kTouch;
            for (Player& p : players_) {
                if (!p.Alive() || p.body->vehicle || !p.body->outside || (p.team == t && !f.away)) continue;
                Vec3 d = p.body->pos - f.pos;
                if (std::fabs(d.y) < 2.5f && d.Flat() < nearest) nearest = d.Flat(), by = &p;
            }
            if (by && by->team != t) TakeFlag(f, *by);
            else if (by || (f.away && now > f.return_at)) ReturnFlag(f, by);
        }
        if (std::string line = ScoreLine(); clock_ && line != line_) line_ = line, clock_->dirty |= 2;
        int ahead = captures_[0] == captures_[1] ? -1 : captures_[0] > captures_[1] ? 0 : 1;
        const bool out[2] = {tickets_[0] <= 0, tickets_[1] <= 0};
        for (int t = 0; t < 2; t++) tickets_[t] = std::max(0.f, tickets_[t]);
        if (out[0] || out[1]) ahead = out[0] && out[1] ? -1 : out[0] ? 1 : 0;
        if (out[0] || out[1] || std::max(captures_[0], captures_[1]) >= kCaptureLimit || now > round_ends_) {
            EndRound(ahead);
            if (clock_) clock_->dirty |= 1;
        }
    }
    void NewCtfRound() {
        for (int t = 0; t < 2; t++) Home(Banner(t)), Moved(Banner(t));
        round_ends_ = Now() + kRoundTime;
        if (clock_) clock_->dirty |= 1;
    }

    // What a bot does: home with the flag if it has it; after its own side's flag if that is gone, the ones near first;
    // along with a friend who has the other's; a few stay by their own; the rest go for the other side's.
    void ChooseCtf(Player& p, double now) {
        Mind& m = p.mind;
        const int own = int(kBannerAt) + p.team, prize = int(kBannerAt) + (p.team ^ 1), stand = int(kStandAt) + p.team;
        const Flag &ours = flags_[size_t(own)], &theirs = flags_[size_t(prize)];
        auto far = [&](int i) { return (flags_[size_t(i)].pos - p.body->pos).Flat(); };
        int side = 0;
        for (const Player& o : players_) side += o.team == p.team;
        auto going = [&](int i) {
            return std::count_if(players_.begin(), players_.end(), [&](const Player& o) {
                return &o != &p && o.bot && o.Alive() && o.team == p.team && o.mind.flag == i;
            });
        };
        int choice = prize;
        if (theirs.carrier == p.slot) choice = stand;
        else if (ours.away && (far(own) < 45 || (going(own) < 4 && (theirs.carrier >= 0 || far(own) < 250)))) choice = own;
        else if (theirs.carrier >= 0) {
            const Vehicle* in = players_[size_t(theirs.carrier)].body->vehicle;  // together in one: home
            choice = far(prize) < 80 && going(prize) < 3 && !(in && in == p.body->vehicle) ? prize : stand;
        }
        else if (far(stand) < 150 && going(stand) < std::max(1, side / 6)) choice = stand;
        const Flag& f = flags_[size_t(choice)];
        bool moving = f.carrier >= 0, exact = f.kind == Flag::kBanner || Carries(p);
        Vec3 at = f.pos;
        double until = now + (moving ? Random(3, 5) : 180);
        if (choice == m.flag && exact && (m.wants_path || m.at < m.path.size()) && (at - m.goal).Flat() < (moving ? 25 : 1)) {
            m.flag_until = until;  // on the way already
            return;
        }
        if (!exact) SpawnPlace(choice, at);
        m.flag = choice, m.goal = at, m.flag_until = until;
        m.wants_path = true, m.path.clear();
    }

    void Build() {
        LOGI("bots: building the match");
        guest.NewLevel();
        ReadKits();
        nav.Clear();
        nav.water = RF(R32(guest.World() + 8) + 0x28);
        LOGI("bots: %u kits, water at %.1f", unsigned(kits_.size()), nav.water);
        players_.clear(), flags_.clear(), corpses_.clear(), shells_.clear(), strikes_.clear(), vehicles_.clear(), trees_.clear();
        round_over_ = 0, searching_ = -1, sea_for_ = -1, bullet_ = 0, searched_.reset();
        tickets_[0] = tickets_[1] = Tickets(), captures_[0] = captures_[1] = 0;
        clock_ = carrying_ = nullptr;
        root_ = Make(kWorldRoot, 0, [](BitWriter& w) { w.U(0, 10), w.B(false); }, nullptr);
        Make(kLevelSettings, 0, [](BitWriter& w) { w.U(0, 8); }, [](BitWriter& w, uint32_t) { w.U(0, 4); });
        for (int t = 0; t < 2; t++) {
            teams_[t] = Make(kTeam, 1, [t](BitWriter& w) { w.U(uint32_t(t), 2); }, [this, t](BitWriter& w, uint32_t m) {
                w.B(m & 1);
                if (m & 1) w.U(uint32_t(std::max(0.f, std::ceil(tickets_[t]))), 12);
            });
        }
        ReadVehicles();
        MakeVehicles();
        if (ctf_) BuildCtf();
        const std::vector<FlagSpot> kFlags = ctf_ ? std::vector<FlagSpot>{} : kLevels[level_].flags;
        if (!ctf_) flags_.resize(kFlags.size());
        for (size_t i = 0; i < kFlags.size(); i++) {
            Flag& f = flags_[i];
            f.name = kFlags[i].name, f.home = f.owner = kFlags[i].owner, f.base = kFlags[i].base;
            f.pos = guest.Ground(kFlags[i].pos);
            LOGI("bots: flag %s at %.1f %.2f %.1f", f.name.c_str(), f.pos.x, f.pos.y, f.pos.z);
            MakeStart(f, i);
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
                if (!p.Alive()) continue;
                if (const Vehicle* v = p.body->vehicle) {
                    w.B(v->seats[size_t(p.body->seat)].open), w.U(link.Ref(v->ghost), 10), w.U(uint32_t(p.body->seat), 4);
                } else {
                    w.B(true), w.U(0, 10);
                }
            }
        });
        possession_->ready = [this](uint32_t m) {
            for (Player& p : players_)
                if (!link.Known(p.ghost) ||
                    (p.Alive() && (!InWorld(p.body->ghost) || (p.body->vehicle && !p.body->seated) || !p.body->outside)))
                    m &= ~(1u << p.slot);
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
                                 w.U(winner_ < 0 ? 7 : players_[0].team == winner_ ? 5 : 2, 4), w.B(false), w.U(0, 32);  // draw, victory, defeat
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
        Vec3 front = flags_[0].pos;
        centre_ = flags_[2].pos;
        if (ctf_) front = flags_[kStandAt + 1].pos, centre_ = (front + flags_[kStandAt].pos) * 0.5f;
        camera_ = camera(kCameraPlayer, centre_);
        camera_->ready = [this](uint32_t m) { return LocalControl() ? m : 0; };
        Vec3 back = front - centre_;
        back.y = 0;
        float length = std::max(1.f, std::sqrt(back.x * back.x + back.z * back.z));
        Vec3 high = centre_ + Vec3{back.x / length * 120, 0, back.z / length * 120};
        high.y = std::max(centre_.y, guest.Ground({high.x, 250, high.z}, 0).y) + 35;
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

    // ---- vehicles

    // Out of any seat at once: dead, or the round is over.
    void LeaveSeat(Player& p) {
        Body& b = *p.body;
        if (Vehicle* v = b.vehicle) {
            v->seats[size_t(b.seat)].rider = -1;
            StillGun(*v, b.seat);
            if (b.seat == 0) v->speed = 0;
            if (!v->parts.empty()) v->parts[0]->dirty |= 1;  // a last sample, still
        }
        if (Vehicle* c = p.mind.car) {
            if (c->claimed == p.slot) c->claimed = -1;
            for (Seat& seat : c->seats)
                if (seat.coming == p.slot) seat.coming = -1;
        }
        p.mind.car = nullptr;
        b.vehicle = nullptr, b.seat = -1, b.seated = false, b.outside = true;
        if (!p.bot && ride_ != kOnFoot) release_ = ride_ == kDriving || ride_ == kGrant, grant_ = false, ride_ = kOnFoot;
    }

    static float TopSpeed(int type) {
        switch (type) {
        case 3: return 10;     // tracked APC
        case 4: return 8.5f;   // tank
        case 5: case 6: return 15;  // 4x4, wheeled APC
        case 8: return 16;     // car
        case 0xC: return 14;   // boat
        default: return 0;     // not one a bot drives
        }
    }
    bool Drivable(const Vehicle& v) const {
        return v.obj && v.health > 0 && TopSpeed(v.type) > 0 && !v.seats.empty() && !v.seats[0].open && link.Known(v.seats[0].sim) &&
               std::none_of(v.seats.begin(), v.seats.end(), [this](const Seat& s) {  // the player at its gun has all of it
                   return s.rider >= 0 && !s.open && !players_[size_t(s.rider)].bot;
               });
    }

    struct Shell;

    // What the client moves tells only where it is: how fast it goes, for those who aim at it, is measured here.
    static void Pace(Vec3& was, Vec3& pace, const Vec3& pos, float dt) {
        Vec3 v = (pos - was) * (1 / std::max(0.01f, dt));
        was = pos;
        pace = v.Length() > 120 ? Vec3{} : pace + (v - pace) * std::min(1.f, 5 * dt);  // put somewhere else, not moved
    }
    bool PlayerDrives(const Vehicle& v) const { return !v.seats.empty() && v.seats[0].rider >= 0 && !players_[size_t(v.seats[0].rider)].bot; }
    Vec3 Motion(const Vehicle& v) const {
        if (PlayerDrives(v)) return v.pace;
        return Aircraft(v.type) ? v.vel : Vec3{std::sin(v.yaw), 0, std::cos(v.yaw)} * v.speed;
    }
    bool Airborne(const Vehicle& v) const {
        return Aircraft(v.type) && (PlayerDrives(v) ? v.pos.y - v.ground > v.rest + 3 : v.flight == 2);
    }

    // ---- fixed guns
    static bool Fixed(int type) { return type == 0xD; }
    bool Free(const Vehicle& v) const {
        return Fixed(v.type) && v.obj && !v.gone && v.health > 0 && v.seats.size() == 1 && v.seats[0].gun && v.seats[0].rider < 0 && link.Known(v.seats[0].sim);
    }
    // Something for a missile of this kind in reach: a helicopter in the air, or a vehicle on the ground.
    bool Quarry(const Vehicle& v, int team) const {
        for (const Player& o : players_) {
            const Vehicle* on = o.Alive() && o.team != team ? o.body->vehicle : nullptr;
            if (!on || Fixed(on->type) || on->health <= 0 || (on->pos - v.pos).Flat() > 260) continue;
            if (v.seats[0].seeks ? Airborne(*on) : !Aircraft(on->type)) return true;
        }
        return false;
    }
    static constexpr int kGunners = 2;  // of a side, at once, one of them on guard: the rest are wanted at the flags
    // A bot near a gun mans it: against an enemy it has seen in front of the gun, or to guard a flag its side holds.
    void WantGun(Player& p, double now) {
        Mind& m = p.mind;
        Body& b = *p.body;
        if (m.car || m.flag < 0 || now < m.next_gun || Carries(p)) return;
        m.next_gun = now + Random(1.5f, 2.5f);
        if (AtFlag(p)) return;  // it takes the flag first
        int manned = 0;
        for (const auto& owned : vehicles_) {
            if (!Fixed(owned->type) || owned->gone || owned->seats.empty()) continue;
            int by = owned->claimed >= 0 ? owned->claimed : owned->seats[0].rider;
            manned += by >= 0 && players_[size_t(by)].bot && players_[size_t(by)].team == p.team;
        }
        if (manned >= kGunners) return;
        const Player* enemy = m.target >= 0 && now - m.last_seen < 2 && players_[size_t(m.target)].Alive() ? &players_[size_t(m.target)] : nullptr;
        Vehicle* best = nullptr;
        float nearest = 1e9f;
        for (auto& owned : vehicles_) {
            Vehicle& v = *owned;
            if (!Free(v) || v.claimed >= 0 || now < v.shunned_until || std::fabs(v.stand.y - b.pos.y) > 6) continue;
            float d = (v.stand - b.pos).Flat();
            if (enemy) {  // to the gun only if it is close and looks his way
                Vec3 to = PreyAt(*enemy) - v.pos;
                if (d > 12 || to.Flat() < 20 || std::fabs(Turn(std::atan2(to.x, to.z) - v.yaw)) > 1.2f) continue;
            }
            if (v.seats[0].missile >= 0) {
                if (enemy && !enemy->body->vehicle) continue;  // no use against a man on foot
                if (d > 60 || !Quarry(v, p.team)) continue;
            } else if (!enemy) {  // on guard
                if (manned) continue;
                const Flag& f = flags_[size_t(m.flag)];
                if (d > 40 || f.owner != p.team || (f.pos - v.pos).Flat() > 45 || (f.pos - b.pos).Flat() > 45) continue;
            }
            if (d < nearest && nav.Line(b.pos, v.stand)) nearest = d, best = &v;
        }
        if (!best) return;
        best->claimed = p.slot, m.car = best, m.car_seat = 0, m.car_until = now + 5 + nearest / 3;
        ToGun(p, *best);
    }
    // Straight there, and only if nothing is in the way: a search for a way that turns out not to exist would hold up the
    // other bots' searches for half a minute.
    static void ToGun(Player& p, const Vehicle& v) {
        Mind& m = p.mind;
        m.goal = v.stand, m.path = {p.body->pos, v.stand}, m.at = 1, m.wants_path = false;
    }
    // On the way to a gun, as Reach.
    bool ReachGun(Player& p, Vehicle& v, double now) {
        Mind& m = p.mind;
        Body& b = *p.body;
        bool close = m.target >= 0 && now - m.last_seen < 0.5 && (PreyAt(players_[size_t(m.target)]) - b.pos).Flat() < 15;
        if (!Free(v) || now > m.car_until || close) {
            if (now > m.car_until) v.shunned_until = now + 60;
            v.claimed = -1, m.car = nullptr, m.next_gun = now + 15;
            ChooseFlag(p, now);
            return true;
        }
        if ((v.stand - b.pos).Flat() > Within(v)) {
            if ((m.goal - v.stand).Flat() > 1 || m.at >= m.path.size()) ToGun(p, v);  // told to go elsewhere, or something in the way
            return true;
        }
        v.claimed = -1, m.car = nullptr;
        v.seats[0].rider = p.slot;
        b.vehicle = &v, b.seat = 0, b.seated = false, b.vel = {}, b.seat_aim = false, b.pos = v.stand;
        v.taken_at = v.busy_at = now;
        b.ghost->dirty |= 4;
        m.wants_path = false, m.path.clear();
        return false;
    }
    // A bot at a fixed gun: until nobody has come for a while, a flag close by needs it, or an enemy is round behind it.
    void ManGun(Player& p, Vehicle& v, double now, float dt) {
        Mind& m = p.mind;
        Body& b = *p.body;
        b.pos = v.stand;
        Seat& seat = v.seats[0];
        bool leave = v.health <= 0 || (!b.seated && now - v.taken_at > 6);
        if (b.seated && !leave) {
            Gunner(p, v, now, dt);
            b.pos = v.stand;
            if (seat.target >= 0) v.busy_at = now;
            bool idle = now - v.busy_at > (seat.missile >= 0 ? 10 : 18), behind = false, lost = false;
            if (seat.target < 0 && m.target >= 0 && now - m.last_seen < 0.5 && now - v.taken_at > 1) {
                const Player& enemy = players_[size_t(m.target)];
                Vec3 to = PreyAt(enemy) - v.pos;  // round behind it, too close, or on foot before a launcher
                behind = to.Flat() < 35 && (std::fabs(Turn(std::atan2(to.x, to.z) - v.yaw)) > 1.3f || to.Flat() < 3 || (seat.missile >= 0 && !enemy.body->vehicle));
            }
            if (seat.target < 0)
                for (const Flag& f : flags_) lost |= (f.pos - v.pos).Flat() < 45 && f.owner == p.team && f.attacker >= 0;
            leave = idle || behind || lost;
        }
        if (!leave) return;
        v.shunned_until = now + 20;
        GetOutBot(p, now);
        m.next_gun = now + 40;
        ChooseFlag(p, now);
    }
    // Missiles from a launcher on the ground: straight on, or after the aircraft it was aimed at.
    void FireMissile(Player& p, const Seat& seat, const Vec3& from, const Vec3& dir) {
        constexpr float kSpeed = 110;
        Shell& shell = seat.seeks ? Launch(kMissile, seat.missile, p.slot, from, dir * kSpeed, 120, 8, 0)
                                  : Launch(kMissile, seat.missile, p.slot, from, dir * kSpeed, 260, 5, 0);
        if (!seat.seeks) return;
        float best = 0.985f;  // within ten degrees of its nose
        for (auto& owned : vehicles_) {
            Vehicle& v = *owned;
            if (!Airborne(v) || v.gone || v.health <= 0 || Empty(v) || SideOf(v) == p.team) continue;
            Vec3 d = v.pos - from;
            if (float along = Dot(d, dir) / std::max(0.1f, d.Length()); d.Length() < 320 && along > best) best = along, shell.after = &v;
        }
    }
    static constexpr float kMissileTurn = 0.9f;  // rad/s
    void Steer(Shell& s, double now, float dt) {
        Vehicle& v = *s.after;
        if (v.gone || v.health <= 0) {
            s.after = nullptr;
            return;
        }
        Vec3 d = v.pos - s.pos;
        float speed = s.vel.Length(), far = d.Length();
        if (far < 4) {  // close enough to go off
            s.boom = now;
            return;
        }
        d = d + Motion(v) * (far / speed);
        Vec3 nose = s.vel * (1 / speed), want = d * (1 / std::max(0.1f, d.Length()));
        float angle = std::acos(std::clamp(Dot(nose, want), -1.f, 1.f));
        if (angle > 1.4f) s.after = nullptr;  // past it
        else if (angle > 0.001f) {
            Vec3 to = nose + (want - nose) * std::min(1.f, kMissileTurn * dt / angle);
            s.vel = to * (speed / std::max(0.1f, to.Length()));
        }
    }

    // ---- boats
    static bool Boat(int type) { return type == 0xC; }
    // the landing a boat lies at, null when it is out on the water
    const Landing* Moored(const Vehicle& v) const {
        const Landing* best = nullptr;
        float nearest = 9;
        for (const Landing& l : Landings(level_))
            if (float d = (Vec3{l.x, 0, l.z} - v.pos).Flat(); d < nearest) nearest = d, best = &l;
        return best;
    }
    // where to stand to get into a vehicle, and how near is near enough
    Vec3 Beside(const Vehicle& v) const {
        if (Fixed(v.type)) return v.stand;
        const Landing* l = Boat(v.type) ? Moored(v) : nullptr;
        return l ? l->foot : v.pos;
    }
    static float Within(const Vehicle& v) { return Aircraft(v.type) ? 7.f : Boat(v.type) ? 5.f : Fixed(v.type) ? 2.2f : 4.5f; }
    bool BotsOut(const Vehicle& v) const {  // bots aboard, and not as the player's crew
        if (!v.seats.empty() && v.seats[0].rider >= 0) return players_[size_t(v.seats[0].rider)].bot;
        return !Empty(v) && std::any_of(v.seats.begin(), v.seats.end(), [this](const Seat& s) { return s.rider >= 0 && players_[size_t(s.rider)].bot; });
    }
    bool AtFlag(const Player& p) const {  // taking the flag it came for, or holding it against someone
        if (p.mind.flag < 0) return false;
        const Flag& f = flags_[size_t(p.mind.flag)];
        return (f.pos - p.body->pos).Flat() < 40 && (f.owner != p.team || f.attacker >= 0);
    }
    // A boat for a bot: it lies at a landing, no other of the side's boats is out with bots, and the landing is no farther
    // than from the side's nearest flag to it.
    bool Sailable(const Vehicle& v, const Body& b) const {
        const Landing* l = Drivable(v) ? Moored(v) : nullptr;
        if (!l) return false;
        for (const auto& o : vehicles_)
            if (o.get() != &v && Boat(o->type) && o->team == v.team && !o->gone && (o->claimed >= 0 || BotsOut(*o))) return false;
        float reach = 1e9f;
        for (const Flag& f : flags_)
            if (f.owner == v.team && f.kind != Flag::kBanner) reach = std::min(reach, (f.pos - l->foot).Flat());
        return (l->foot - b.pos).Flat() < std::clamp(reach + 60, 150.f, 290.f);
    }

    bool Occupied(const Landing& l, const Vehicle& but) const {  // another boat lies there
        return std::any_of(vehicles_.begin(), vehicles_.end(), [&](const auto& o) {
            return o.get() != &but && Boat(o->type) && !o->gone && std::fabs(o->speed) < 1 && (o->pos - Vec3{l.x, 0, l.z}).Flat() < 14;
        });
    }

    // Where to next: a landing near a flag to take, to go ashore there; if there is none, past the landings for a while,
    // toward the other side's boats if any are out; then back to a shore of its own.
    void Voyage(Player& p, Vehicle& v, double now) {
        std::span<const Landing> all = Landings(level_);
        v.landing = -1, v.voyage_flag = -1, v.ashore = false;
        float best = 1e9f;
        auto open = [&](size_t i) { return !(v.cut_off >> i & 1); };
        for (size_t i = 0; i < all.size(); i++)
            for (size_t f = 0; f < flags_.size(); f++) {
                float walk = (flags_[f].pos - all[i].foot).Flat();
                if (!open(i) || flags_[f].base || flags_[f].carrier >= 0 || flags_[f].owner == p.team || walk > 140 || Occupied(all[i], v) || (Vec3{all[i].x, 0, all[i].z} - v.pos).Flat() < 40) continue;
                if (float score = walk * Random(0.7f, 1.4f); score < best) best = score, v.landing = int(i), v.voyage_flag = int(f), v.ashore = true;
            }
        if (v.landing < 0) {
            if (!v.patrol_until) v.patrol_until = now + 90;
            bool home = now > v.patrol_until;
            const Vehicle* prey = nullptr;
            for (const auto& o : vehicles_)
                if (Boat(o->type) && !o->gone && o->health > 0 && !Empty(*o) && SideOf(*o) != p.team) prey = o.get();
            for (size_t i = 0; i < all.size(); i++) {
                Vec3 at{all[i].x, 0, all[i].z};
                float far = (at - v.pos).Flat(), score = Random(0, 100);
                if (!open(i) || (home ? Occupied(all[i], v) : far < 60)) continue;
                if (home) {
                    score = 1e6f;
                    for (const Flag& f : flags_)
                        if (f.owner == p.team && f.kind != Flag::kBanner) score = std::min(score, (f.pos - all[i].foot).Flat());
                    score += far * 0.5f;
                } else if (prey) {
                    score = (at - prey->pos).Flat();
                }
                if (score < best) best = score, v.landing = int(i), v.ashore = home;
            }
        }
        if (v.landing < 0) {  // no way to any: try them all again
            v.cut_off = 0;
            return;
        }
        v.leg_until = now + 25 + (Vec3{all[size_t(v.landing)].x, 0, all[size_t(v.landing)].z} - v.pos).Flat() / 3;
        MakeFor(p, all[size_t(v.landing)]);
    }
    static void NewVoyage(Vehicle& v, double now) {
        v.landing = v.voyage_flag = -1, v.ashore = false, v.cut_off = 0;
        v.sailing_since = now, v.patrol_until = v.stuck_since = v.reverse_until = 0;
    }
    // toward a landing, by a way still to be found
    static void MakeFor(Player& p, const Landing& l) {
        p.mind.goal = {l.x, 0, l.z}, p.mind.path.clear(), p.mind.at = 0, p.mind.wants_path = true;
    }

    // A bot at a boat's wheel: along its way over the water, the hull kept off the shore, the piers and other boats.
    void Sail(Player& p, double now, float dt) {
        Mind& m = p.mind;
        Body& b = *p.body;
        Vehicle& v = *b.vehicle;
        if (!b.seated || v.health <= 0) return;
        bool waiting = false, busy = false;  // crew on its way; a gunner with someone to shoot at
        for (const Seat& seat : v.seats) {
            if (seat.coming >= 0 && now < v.wait_until) waiting = true;
            if (seat.rider >= 0 && seat.rider != p.slot && !players_[size_t(seat.rider)].body->seated && now < v.wait_until) waiting = true;
            if (seat.rider >= 0 && seat.gun && seat.target >= 0) busy = true;
        }
        if (GunFree(v) && now < v.taken_at + kCrewWait && (v.pos - v.taken_from).Flat() < 5) {
            waiting = true;
            if (now > m.next_car) Recruit(p, v, now), m.next_car = now + 1;
        }
        std::span<const Landing> all = Landings(level_);
        if (v.landing >= 0 && v.ashore && Occupied(all[size_t(v.landing)], v)) v.landing = -1;  // taken meanwhile
        if (v.landing >= 0 && now > v.leg_until) v.cut_off |= 1u << v.landing, v.landing = -1;
        if (v.landing < 0 && !waiting) Voyage(p, v, now);
        const Landing* to = v.landing >= 0 ? &all[size_t(v.landing)] : nullptr;
        float left = to ? (Vec3{to->x, 0, to->z} - v.pos).Flat() : 1e9f;
        if (to && left < (v.ashore ? 5.f : 20.f)) {
            if (!v.ashore) {
                v.landing = -1;
                return;
            }
            if (std::fabs(v.speed) < 2.5f) {
                Disembark(p, now);
                return;
            }
        }
        if (now > v.sailing_since + 300) {  // it can't get anywhere: nobody stays out on the water for good
            if (Moored(v)) Disembark(p, now);
            else WreckVehicle(v, nullptr);
            return;
        }
        float top = TopSpeed(v.type), want = 0, steer = 0;
        for (size_t k = m.at; k < m.path.size() && k < m.at + 6; k++)  // on from the nearest point ahead: one it went wide of is past
            if ((m.path[k] - v.pos).Flat() < (m.path[m.at] - v.pos).Flat()) m.at = k;
        while (m.at < m.path.size() && (m.path[m.at] - v.pos).Flat() < 8) m.at++;
        if (to && !m.wants_path) {
            Vec3 next{to->x, 0, to->z};
            size_t k = m.at;
            while (k + 1 < m.path.size() && (m.path[k] - v.pos).Flat() < 11) k++;
            if (k < m.path.size()) next = m.path[k];
            Vec3 d = next - v.pos;
            steer = Turn(std::atan2(d.x, d.z) - v.yaw);
            if (std::fabs(steer) < 2.4f || m.avoid == 0) m.avoid = steer < 0 ? -1.f : 1.f;
            else steer = std::fabs(steer) * m.avoid;  // right about: on round the way it began
            want = top * std::clamp(1.25f - std::fabs(steer), 0.2f, 1.f);
            if (busy) want *= v.ashore ? 0.7f : 0.4f;
            if (v.ashore) want = std::min(want, 1.8f + left * 0.35f);
        }
        if (now < v.reverse_until) want = -4, steer = m.reverse_turn;
        if (waiting) want = 0, steer = 0;
        v.speed += std::clamp(want - v.speed, -4.5f * dt, 3.5f * dt);
        float rate = 0.3f + std::min(std::fabs(v.speed), 7.f) * 0.07f, turn = std::clamp(steer, -rate * dt, rate * dt);
        if (v.speed < 0) turn = -turn;
        v.yaw = Turn(v.yaw + turn);
        Vec3 forward{std::sin(v.yaw), 0, std::cos(v.yaw)}, side{forward.z, 0, -forward.x};
        Vec3 middle{v.pos.x, nav.water, v.pos.z}, next = v.pos + forward * (v.speed * dt);
        if (std::fabs(v.speed) > 0.05f) {
            float reach = v.speed > 0 ? 6.5f + v.speed * 0.25f : -6;
            Vec3 bow = middle + forward * reach, at;
            bool blocked = !sea.solid(bow + Vec3{0, 1, 0}, bow - Vec3{0, 150, 0}, at) || at.y > nav.water - 0.6f;  // aground, or off the map
            for (float s : {0.f, 2.f, -2.f})
                for (float h : {0.5f, 1.6f})
                    blocked = blocked || sea.solid(middle + side * s + Vec3{0, h, 0}, bow + side * s + Vec3{0, h, 0}, at);
            for (const auto& o : vehicles_) {
                if (o.get() == &v || o->gone || !Boat(o->type)) continue;
                Vec3 d = o->pos - v.pos;
                float along = (d.x * forward.x + d.z * forward.z) * (v.speed > 0 ? 1.f : -1.f), across = std::fabs(d.x * side.x + d.z * side.z);
                if (along <= 0 || along > 26 || across > 7) continue;
                if (along < 13 && across < 5) blocked = true;
                else if (v.speed > 0) v.yaw = Turn(v.yaw + (d.x * side.x + d.z * side.z > 0 ? -rate : rate) * dt), v.speed = std::min(v.speed, 5.f);
            }
            if (blocked) next = v.pos, v.speed = 0;
        }
        if (std::fabs(v.speed) < 0.4f && std::fabs(want) > 0) {
            if (!v.stuck_since) v.stuck_since = now;
            if (now - v.stuck_since > 1.5) {
                v.stuck_since = 0;
                if (to && left < 14 && v.ashore && Moored(v)) {  // as near as it gets
                    Disembark(p, now);
                    return;
                }
                bool back = now < v.reverse_until;  // it can't back off either
                v.reverse_until = back ? 0 : now + 2.5;
                m.reverse_turn = steer >= 0 ? -1.f : 1.f;
                if (to && ++m.car_stuck > 4) v.cut_off |= 1u << v.landing, v.landing = -1, m.car_stuck = 0;
                else if (to) MakeFor(p, *to);
            }
        } else {
            v.stuck_since = 0;
        }
        // the bow up with speed, over into a turn, and a little swell
        float pitch = -0.07f * v.speed / top + 0.012f * std::sin(float(now) * 1.3f + float(p.slot));
        float roll = kBankLeft * std::clamp(turn / std::max(dt, 0.001f) * v.speed * 0.02f, -0.16f, 0.16f) + 0.015f * std::sin(float(now) * 0.9f);
        v.pitch += std::clamp(pitch - v.pitch, -0.25f * dt, 0.25f * dt), v.roll += std::clamp(roll - v.roll, -0.4f * dt, 0.4f * dt);
        v.pos = {next.x, nav.water, next.z};
        if (!v.parts.empty()) v.parts[0]->dirty |= 1;
        b.pos = v.pos, b.vel = forward * v.speed, b.yaw = Turn(-v.yaw);
        b.ghost->dirty |= 4;
    }

    // Ashore: each of the crew follows when the wheel is free, all to the flag they came for.
    void Disembark(Player& p, double now) {
        Vehicle& v = *p.body->vehicle;
        v.shunned_until = now + 45, v.landing = -1, v.pitch = v.roll = 0;
        GetOutBot(p, now);
        if (int f = v.voyage_flag; !ctf_ && f >= 0 && flags_[size_t(f)].owner != p.team) {
            Vec3 at;
            SpawnPlace(f, at);
            p.mind.flag = f, p.mind.goal = at, p.mind.flag_until = now + 180;
        } else {
            ChooseFlag(p, now);
        }
    }
    // Riding in a boat with nobody at the wheel: out if it lies at a landing, else to the wheel.
    void TakeOver(Player& p, Vehicle& v, double now) {
        if (Moored(v)) {
            Disembark(p, now);
            return;
        }
        if (v.seats[0].rider >= 0 || !link.Known(v.seats[0].sim)) return;
        StillGun(v, p.body->seat);
        v.seats[size_t(p.body->seat)].rider = -1, v.seats[0].rider = p.slot;
        p.body->seat = 0, p.body->seated = false;
        p.body->ghost->dirty |= 4;
        NewVoyage(v, now), p.mind.car_stuck = 0;
        p.mind.wants_path = false, p.mind.path.clear();
    }

    // A bot with far to go takes an empty vehicle of its side close by.
    // Capture the Flag: a boat is for going after the other side's flag, where it can land near that.
    bool Errand(const Player& p) const {
        const Flag& f = flags_[kBannerAt + size_t(p.team ^ 1)];
        if (p.mind.flag != int(kBannerAt) + (p.team ^ 1) || f.carrier >= 0) return false;
        for (const Landing& l : Landings(level_))
            if ((l.foot - f.pos).Flat() < 140) return true;
        return false;
    }

    void WantVehicle(Player& p, double now) {
        Mind& m = p.mind;
        Body& b = *p.body;
        if (m.car || m.flag < 0 || now < m.next_car || (m.target >= 0 && now - m.last_seen < 2)) return;
        m.next_car = now + 3;
        bool walk = (flags_[size_t(m.flag)].pos - b.pos).Flat() < 140;  // near enough to walk
        Vehicle* best = nullptr;
        float nearest = 1e9f;
        for (auto& owned : vehicles_) {
            Vehicle& v = *owned;
            if (v.team != p.team || v.seats.empty() || v.seats[0].rider >= 0 || v.claimed >= 0 || now < v.shunned_until) continue;
            if (ctf_ && Boat(v.type) && !Errand(p)) continue;
            bool air = Flyable(v);  // a helicopter standing near is always worth taking
            if (!air && ((Boat(v.type) ? AtFlag(p) : walk) || !Drivable(v))) continue;
            float d = (Beside(v) - b.pos).Flat();
            bool near = Boat(v.type) ? Sailable(v, b) : d < (air ? 70.f : 50.f);
            float keen = air ? 40.f : Boat(v.type) ? 60.f : 0.f;
            if (near && d - keen < nearest) nearest = d - keen, best = &v;
        }
        if (!best) return;
        best->claimed = p.slot, m.car = best, m.car_seat = 0, m.car_until = now + 35 + (Boat(best->type) ? (Beside(*best) - b.pos).Flat() / 4 : 0);
        if (Boat(best->type)) best->shunned_until = now + 60;  // the next to try, if this one doesn't get there
        m.goal = Beside(*best), m.wants_path = true, m.path.clear();
        best->taken_at = now, Recruit(p, *best, now);  // a crew, while the side is still about
    }

    // Someone of a side at the controls, or a bot on its way to them.
    bool Piloted(const Vehicle& v, int team) const {
        return v.claimed >= 0 || (v.seats[0].rider >= 0 && players_[size_t(v.seats[0].rider)].team == team);
    }

    // On the way to a vehicle: false while walking there, true when that is off and the bot goes on as before.
    bool Reach(Player& p, double now) {
        Mind& m = p.mind;
        Body& b = *p.body;
        Vehicle& v = *m.car;
        if (Fixed(v.type)) return ReachGun(p, v, now);
        if (m.car_seat > 0) {  // to ride: while its driver waits
            Seat& seat = v.seats[size_t(m.car_seat)];
            bool near = m.target >= 0 && now - m.last_seen < 0.5 &&  // an enemy: a helicopter's gunner minds only one close by
                        ((!Aircraft(v.type) && !Boat(v.type)) || (players_[size_t(m.target)].body->pos - b.pos).Flat() < 30);
            bool pilot = Piloted(v, p.team);  // one at the controls, or on his way
            bool off = !pilot || Carries(p) || (Boat(v.type) && !Moored(v)) || v.health <= 0 || seat.rider >= 0 || !link.Known(seat.sim) || now > v.wait_until || near;
            if (off) {
                if (seat.coming == p.slot) seat.coming = -1;
                m.car = nullptr, m.car_seat = 0, m.next_car = now + 10;
                ChooseFlag(p, now);
                return true;
            }
            if (Vec3 at = Beside(v); (at - b.pos).Flat() > Within(v)) {
                if ((m.goal - at).Flat() > 3) m.goal = at, m.path.clear(), m.wants_path = true;
                return true;
            }
            seat.coming = -1, seat.rider = p.slot;
            b.vehicle = &v, b.seat = m.car_seat, b.seated = false, b.vel = {}, b.seat_aim = false;
            b.ghost->dirty |= 4;
            m.car = nullptr, m.car_seat = 0;
            return false;
        }
        bool air = Aircraft(v.type);
        if (!(air ? Flyable(v) : Drivable(v)) || (Boat(v.type) && (Carries(p) || !Moored(v))) || v.seats[0].rider >= 0 ||
            (m.target >= 0 && now - m.last_seen < 0.5 && (!Boat(v.type) || (players_[size_t(m.target)].body->pos - b.pos).Flat() < 30))) {
            v.claimed = -1, m.car = nullptr, m.next_car = now + 10;
            if (m.flag >= 0) m.goal = flags_[size_t(m.flag)].pos, m.path.clear(), m.wants_path = true;
            else ChooseFlag(p, now);
            return true;
        }
        if (now > m.car_until) {  // it is taking too long
            if (air || Boat(v.type)) v.shunned_until = now + 120;  // likely out of reach on foot
            v.claimed = -1, m.car = nullptr, m.next_car = now + 15;
            ChooseFlag(p, now);
            return true;
        }
        if (Vec3 at = Beside(v); (at - b.pos).Flat() > Within(v)) {  // walking there along the path
            if (!air && GunFree(v) && now > m.next_car) Recruit(p, v, now), m.next_car = now + 1;
            if ((m.goal - at).Flat() > 3) m.goal = at, m.path.clear(), m.wants_path = true;
            return true;
        }
        v.claimed = -1, m.car = nullptr;
        ChooseFlag(p, now);
        bool crew = std::any_of(v.seats.begin() + 1, v.seats.end(), [](const Seat& s) { return s.rider >= 0 || s.coming >= 0; });
        if (!air && !Boat(v.type) && (m.flag < 0 || (!crew && (flags_[size_t(m.flag)].pos - b.pos).Flat() < 100))) {  // no need now
            m.next_car = now + 20;
            return true;
        }
        Seat& seat = v.seats[0];
        seat.rider = p.slot;
        b.vehicle = &v, b.seat = 0, b.seated = false, b.vel = {}, b.pos = v.pos;
        v.taken_at = now, v.taken_from = v.pos;
        b.ghost->dirty |= 4;
        if (air) {  // a pilot needs no way over the ground; he waits for gunners while the blades spin up
            v.flight = 1, v.vel = {}, v.prey = -1, v.run_until = 0;
            m.wants_path = false, m.path.clear();
            Recruit(p, v, now);
            return false;
        }
        if (Boat(v.type)) {
            NewVoyage(v, now);
            m.car_stuck = 0, m.wants_path = false, m.path.clear();
            v.wait_until = std::min(v.wait_until, now + 15);
            Recruit(p, v, now);
            return false;
        }
        m.car_stuck = 0, m.car_best = (flags_[size_t(m.flag)].pos - v.pos).Flat();
        v.wait_until = std::min(v.wait_until, now + 12);
        Recruit(p, v, now);
        m.goal = flags_[size_t(m.flag)].pos, m.path.clear(), m.wants_path = true;  // a path wide enough for it
        return false;
    }

    void Recruit(Player& driver, Vehicle& v, double now) {
        bool boat = Boat(v.type);     // a boat too, but nobody only to ride along
        bool air = Aircraft(v.type);  // a helicopter takes gunners, who wait longer and come farther
        if (now >= v.wait_until) v.wait_until = now;
        std::vector<size_t> order;  // the guns first, then the seats a soldier shoots from, then the rest
        for (int want = 0; want < 3; want++)
            for (size_t k = 1; k < v.seats.size(); k++)
                if ((v.seats[k].gun ? 0 : v.seats[k].open ? 1 : 2) == want) order.push_back(k);
        for (size_t k : order) {
            Seat& seat = v.seats[k];
            if (seat.rider >= 0 || seat.coming >= 0 || !link.Known(seat.sim) || ((air || boat) && !seat.gun && !seat.open)) continue;
            Player* best = nullptr;
            float nearest = air ? 130.f : boat ? 90.f : v.seats[0].rider >= 0 ? 25.f : 50.f;  // only from close by once the driver sits waiting
            for (Player& o : players_) {
                if (!o.bot || !o.Alive() || o.team != driver.team || o.body->vehicle || !o.body->outside || o.mind.car) continue;
                if ((o.mind.target >= 0 && now - o.mind.last_seen < 2) || (boat && AtFlag(o)) || Carries(o)) continue;
                float d = (o.body->pos - Beside(v)).Flat();
                if (boat && v.claimed >= 0) d = std::min(d, (o.body->pos - driver.body->pos).Flat());  // along with him, all the way there
                if (d < nearest) nearest = d, best = &o;
            }
            if (!best) break;
            Mind& m = best->mind;
            seat.coming = best->slot, m.car = &v, m.car_seat = int(k);
            m.goal = Beside(v), m.path.clear(), m.wants_path = true;
            v.wait_until = boat ? now + 10 + (best->body->pos - m.goal).Flat() / 5 : air ? std::min(now + 25, v.taken_at + 28) : now + (v.seats[0].rider >= 0 ? 12 : 35);
        }
    }

    // A bot drives: along its path, the vehicle kept on the ground here, the client shown where it is.
    // Is a spot on the way of a bot, give or take, or between him and the point he steers for? And how high is the way there?
    static bool OnWay(const Mind& m, const Vec3& from, const Vec3& aim, const Vec3& at, float& height) {
        if (m.at >= m.path.size()) return false;
        float best = 2.5f;
        size_t first = std::max<size_t>(m.at, 12) - 12, last = std::min(m.at + 2, m.path.size() - 1);
        for (size_t i = first; i <= last; i++) {
            Vec3 a = i < last ? m.path[i] : from, d = (i < last ? m.path[i + 1] : aim) - a, to = at - a;
            float t = std::clamp((to.x * d.x + to.z * d.z) / std::max(0.01f, d.x * d.x + d.z * d.z), 0.f, 1.f);
            if (float off = (a + d * t - at).Flat(); off < best) best = off, height = a.y + d.y * t;
        }
        return best < 2.5f;
    }
    void Drive(Player& p, double now, float dt) {
        Mind& m = p.mind;
        Body& b = *p.body;
        Vehicle& v = *b.vehicle;
        if (Fixed(v.type)) {
            ManGun(p, v, now, dt);
            return;
        }
        if (Aircraft(v.type) && b.seat == 0) {
            Fly(p, now, dt);
            return;
        }
        if (b.seat != 0) {  // riding: out when the driver is, though not from a helicopter in the air
            b.pos = v.pos;
            bool pilot = Piloted(v, p.team);  // the crew waits for a driver on his way
            if (b.seated && !pilot && Boat(v.type) && v.health > 0) TakeOver(p, v, now);
            else if (b.seated && (!pilot || v.health <= 0) && !(Aircraft(v.type) && v.flight)) GetOutBot(p, now);
            else if (b.seated && v.seats[size_t(b.seat)].gun) Gunner(p, v, now, dt);
            else if (b.seated && v.seats[size_t(b.seat)].open) Passenger(p, v, now, dt);
            return;
        }
        if (Boat(v.type)) {
            Sail(p, now, dt);
            return;
        }
        if (!b.seated) return;    // the client has not put the soldier in the seat yet
        bool waiting = false;
        for (const Seat& seat : v.seats)
            if (seat.coming >= 0 && now < v.wait_until) waiting = true;
        for (const Seat& seat : v.seats)
            if (seat.rider >= 0 && seat.rider != p.slot && !players_[size_t(seat.rider)].body->seated && now < v.wait_until) waiting = true;
        if (m.flag < 0 || now > m.flag_until) {
            int was = m.flag;
            ChooseFlag(p, now);
            if (m.flag >= 0) m.car_best = (flags_[size_t(m.flag)].pos - v.pos).Flat();
            if (m.flag != was || !ctf_) m.car_stuck = 0;
        }
        while (m.at < m.path.size() && (m.path[m.at] - v.pos).Flat() < 5) m.at++;
        bool there = m.flag >= 0 && (flags_[size_t(m.flag)].pos - v.pos).Flat() < 28;
        if (!there && !m.wants_path && m.at >= m.path.size() && m.car_stuck <= 3) {  // the way ran out short of the flag
            m.car_stuck++, m.path.clear(), m.wants_path = true, m.goal = flags_[size_t(m.flag)].pos;
        }
        if (there || v.health <= 0 || m.car_stuck > 3) {
            if (!there && now - v.taken_at < 50 && (v.pos - v.taken_from).Flat() < 20) v.shunned_until = now + 120;
            GetOutBot(p, now);
            return;
        }
        float top = TopSpeed(v.type), want = 0, steer = 0;
        Vec3 aim = v.pos;
        if (m.at < m.path.size()) {
            size_t k = m.at;  // a point some way on, so the corners are cut a little
            while (k + 1 < m.path.size() && (m.path[k] - v.pos).Flat() < 7) k++;
            aim = m.path[k];
            Vec3 d = aim - v.pos;
            steer = Turn(std::atan2(d.x, d.z) - v.yaw);
            want = top * std::clamp(1.3f - std::fabs(steer), 0.3f, 1.f);
        }
        const VehicleGun* gun = DriverGun(v.type);
        Player* enemy = gun && m.target >= 0 && players_[size_t(m.target)].Alive() && now - m.last_seen < 1.5
                            ? &players_[size_t(m.target)] : nullptr;
        if (enemy) {
            Vec3 d = enemy->body->pos - v.pos;
            float far = d.Flat();
            if (far < gun->range) {
                float off = Turn(std::atan2(d.x, d.z) - v.yaw);
                steer = off;
                want = std::fabs(off) > 0.35f || v.type == 4 ? 0.f : want * 0.5f;  // a tank stops to shoot
                if (std::fabs(off) < 0.05f + 1.5f / std::max(far, 1.f) && now > v.next_shot && now - m.last_seen < 0.5 && !v.human) {
                    v.shots++, v.burst++;
                    v.next_shot = now + (v.burst >= gun->burst ? std::max(gun->interval, 1.4f) : gun->interval);
                    if (v.burst >= gun->burst) v.burst = 0;
                    if (!v.parts.empty()) v.parts[0]->dirty |= 1;
                }
            }
        }
        if (now < m.avoid_until && want > 0) steer = m.avoid, want = std::min(want, 4.f);  // a wall to one side ahead
        if (now < v.reverse_until) want = -4, steer = m.reverse_turn;
        if (GunFree(v) && now < v.taken_at + kCrewWait && (v.pos - v.taken_from).Flat() < 5 && !(m.target >= 0 && now - m.last_seen < 2)) {
            waiting = true;  // a little while for someone to man the gun
            if (now > m.next_car) Recruit(p, v, now), m.next_car = now + 1;
        }
        if (waiting) want = 0, steer = 0;
        v.speed += std::clamp(want - v.speed, -9 * dt, 4 * dt);
        float rate = 0.25f + std::min(std::fabs(v.speed), 6.f) * 0.12f;  // a tracked vehicle turns on the spot
        if (v.ledge) rate = 1.2f;  // no room to back off on a bridge
        v.ledge = false;
        v.yaw = Turn(v.yaw + std::clamp(steer, -rate * dt, rate * dt));
        Vec3 forward{std::sin(v.yaw), 0, std::cos(v.yaw)};
        Vec3 next = v.pos + forward * (v.speed * dt);
        float reach = v.speed >= 0 ? 3.5f : -3.5f;
        Vec3 side{forward.z, 0, -forward.x};
        if (std::fabs(v.speed) > 0.05f)
            for (float s : {0.f, 1.1f, -1.1f}) {
                Guest::Hit h = guest.Ray(v.pos + side * s + Vec3{0, 1.3f, 0}, v.pos + side * s + forward * reach + Vec3{0, 1.3f, 0},
                                         Guest::kAll & ~Guest::kSoldiers);
                if (!h.hit || (h.entity && v.obj && h.entity == v.obj + 4)) continue;
                // the ground rising ahead is not a wall: a surface that faces up enough to drive on. A wall, a barrier
                // or another vehicle faces sideways.
                bool vehicle = false;
                for (auto& owned : vehicles_) vehicle |= owned->obj && h.entity == owned->obj + 4;
                if (!vehicle && h.normal.y > 0.6f) continue;
                if (s != 0 && reach > 0 && (h.at - v.pos).Flat() > 1.8f) {  // a wall ahead to one side: turn away from it
                    m.avoid = s > 0 ? -1.f : 1.f, m.avoid_until = now + 0.6;
                    v.speed = std::min(v.speed, 4.f);
                    continue;
                }
                next = v.pos, v.speed = 0;
                break;
            }
        if (std::fabs(v.speed) > 0.05f && v.type != 0xC) {  // a land vehicle keeps out of the water
            Vec3 probe = v.pos + forward * (v.speed >= 0 ? 4.f : -4.f);
            float road = 0;  // where its way leads, the ground ahead is the way's, however it climbs and whatever is overhead
            bool way = v.speed > 0 && OnWay(m, v.pos - Vec3{0, v.rest, 0}, aim, probe, road) && std::fabs(road - (v.pos.y - v.rest)) < 4.5f;
            if (way) probe.y = road - 1;
            Guest::Hit g = guest.Ray(probe + Vec3{0, 3, 0}, probe - Vec3{0, 8, 0}, 1 | 2);
            bool steep = !way && v.speed > 0 && g.hit && g.at.y - (v.pos.y - v.rest) > 3.2f;  // no road: a hillside nobody gets down from
            // Nor over an edge or up on a crate: the land rises and falls by degrees, a trench or a wall's top all at once.
            // A crack in the ground, or the space between two beams, is no edge.
            float land = v.pos.y - v.rest;
            int low = 0;
            float ahead = v.speed > 5 ? 4.6f : 3.6f;  // it stops at once; a narrow bridge leaves no more room
            for (float far = 0.5f; far < ahead && !steep; far += 0.5f) {
                Vec3 at = v.pos + forward * (v.speed >= 0 ? far : -far);
                Guest::Hit h = guest.Ray({at.x, land + 2, at.z}, {at.x, land - 8, at.z}, 1 | 2);
                if (h.hit && h.at.y > land - 1.2f - 0.5f * float(low)) land = h.at.y, low = 0;
                else steep = v.ledge = ++low >= 3;
            }
            if (Under(next.x, next.z, v.pos.y, v.rest) > v.pos.y - v.rest + 1.4f) steep = true;  // as Place finds it
            if (!g.hit || g.at.y < nav.water + 0.2f || steep) next = v.pos, v.speed = 0;
        }
        float left = m.flag >= 0 ? (flags_[size_t(m.flag)].pos - v.pos).Flat() : 0;
        if (left < m.car_best - 12) m.car_best = left, m.car_stuck = 0;  // real progress
        if (std::fabs(v.speed) < 0.6f && want > 0) {
            if (!v.stuck_since) v.stuck_since = now;
            if (now - v.stuck_since > 1.5) {  // back off at an angle, then find a way from there
                v.reverse_until = now + 2.2, v.stuck_since = 0, m.car_stuck++;
                m.reverse_turn = steer >= 0 ? -1.f : 1.f;
                m.path.clear(), m.wants_path = true, m.goal = flags_[size_t(m.flag)].pos;
            }
        } else if (want <= 0 || std::fabs(v.speed) > 1) {
            v.stuck_since = 0;
        }
        Place(v, next);
        b.pos = v.pos, b.vel = forward * v.speed, b.yaw = Turn(-v.yaw);
        b.ghost->dirty |= 4;
    }

    // ---- helicopters
    bool Flyable(const Vehicle& v) const {
        return v.obj && v.health > 0 && !v.gone && Aircraft(v.type) && v.flight == 0 && !v.seats.empty() && !v.seats[0].open &&
               v.seats[0].rider < 0 && link.Known(v.seats[0].sim) &&
               std::none_of(v.seats.begin(), v.seats.end(), [this](const Seat& s) { return s.rider >= 0 && !players_[size_t(s.rider)].bot; });  // bot gunners may wait in it
    }
    // the top of whatever is under a point: the ground, a roof, the water; false off the edge of the map
    bool Floor(float x, float z, float& y) {
        Guest::Hit h = guest.Ray({x, 350, z}, {x, -150, z}, 1 | 2);
        if (!h.hit) return false;
        y = std::max(h.at.y, nav.water);
        return true;
    }
    static float AirSpeed(int type) { return type == 9 ? 40.f : 34.f; }  // the Littlebird is quicker
    Vec3 PreyAt(const Player& o) const { return o.body->vehicle && !Fixed(o.body->vehicle->type) ? o.body->vehicle->pos : o.body->pos; }
    Vec3 Middle() const {
        Vec3 sum{};
        for (const Flag& f : flags_) sum = sum + f.pos;
        return flags_.empty() ? sum : sum * (1.f / float(flags_.size()));
    }

    // A bot pilot: up once the blades are turning, then over the ground at a safe height to its flag, round it, and
    // down on anyone of the other side it sees there with rockets, in passes.
    void Fly(Player& p, double now, float dt) {
        Mind& m = p.mind;
        Body& b = *p.body;
        Vehicle& v = *b.vehicle;
        if (!b.seated) return;  // the client has not put him in the seat yet
        v.rotor = std::min(1.f, v.rotor + dt / 4);
        Spin(v, dt);
        if (v.flight == 1) {
            if (float y; Floor(v.pos.x, v.pos.z, y)) v.ground = y;
            if (now < v.taken_at + 20 && now > m.next_car) Recruit(p, v, now), m.next_car = now + 1;  // gunners, while it spins up
            bool waiting = false;  // gunners on their way, or getting in
            for (const Seat& seat : v.seats)
                if ((seat.coming >= 0 && now < v.wait_until) ||
                    (seat.rider >= 0 && seat.rider != p.slot && !players_[size_t(seat.rider)].body->seated && now < v.wait_until))
                    waiting = true;
            if (v.rotor >= 1 && !waiting) v.flight = 2, v.vel = {0, 3, 0};
            if (!v.parts.empty()) v.parts[0]->dirty |= 1;
            b.pos = v.pos, b.vel = {};
            b.ghost->dirty |= 4;
            return;
        }
        if (m.flag < 0 || now > m.flag_until) ChooseFlag(p, now);
        m.wants_path = false, m.path.clear();
        Hunt(p, v, now);
        Player* prey = v.prey >= 0 && players_[size_t(v.prey)].Alive() ? &players_[size_t(v.prey)] : nullptr;
        Vec3 dest = m.flag >= 0 ? flags_[size_t(m.flag)].pos : Middle();
        Vec3 heading{std::sin(v.yaw), 0, std::cos(v.yaw)};
        float speed = AirSpeed(v.type), above = 30, low = 0;  // low: a height kept over the prey
        bool face = false;
        Vec3 look;
        if (now < v.run_until) {  // out past the prey after a pass, to come round again
            dest = v.run_to;
            if ((dest - v.pos).Flat() < 30) v.run_until = 0;
        } else if (prey) {
            Vec3 at = PreyAt(*prey);
            float far = (at - v.pos).Flat();
            if (far < 60) {  // too close to shoot at: on past it
                float y;
                v.run_to = at + heading * 180;
                if (!Floor(v.run_to.x, v.run_to.z, y)) v.run_to = at + (Middle() - at) * (180 / std::max(1.f, (Middle() - at).Flat()));
                v.run_until = now + 10;
                dest = v.run_to;
            } else {
                dest = at;
                if (far < 250) speed = std::clamp(far * 0.12f, 10.f, 24.f), face = true, look = at, low = at.y + 26;
            }
        } else if ((dest - v.pos).Flat() < 90) {  // round the flag
            v.orbit += dt * 0.2f;
            dest = dest + Vec3{std::sin(v.orbit) * 75, 0, std::cos(v.orbit) * 75};
            speed *= 0.55f;
        }
        Vec3 to = dest - v.pos;
        to.y = 0;
        float far = to.Flat();
        Vec3 want = far > 1 ? to * (std::min(speed, far * 0.45f + 2) / far) : Vec3{};
        // the height: over whatever is under the way ahead
        float ground = v.pos.y - 30, y;
        bool edge = false;
        if (Floor(v.pos.x, v.pos.z, y)) ground = y;
        v.ground = ground;
        float floor = ground;
        for (float t : {1.5f, 3.f, 5.f}) {
            Vec3 a = v.pos + Vec3{v.vel.x, 0, v.vel.z} * t;
            if (Floor(a.x, a.z, y)) floor = std::max(floor, y);
            else edge = true;
        }
        if (edge) {  // the map ends ahead: back toward the middle
            Vec3 in = Middle() - v.pos;
            in.y = 0;
            want = in * (speed * 0.6f / std::max(1.f, in.Flat()));
            face = false;
        }
        float aim = std::max(floor + above, low);
        Vec3 flat{v.vel.x, 0, v.vel.z};
        float moving = flat.Flat();
        if (moving > 2) {  // something in the way ahead: up, and slow down
            Guest::Hit h = guest.Ray(v.pos, v.pos + flat * ((moving * 2.5f + 15) / moving), 1 | 2);
            if (h.hit) aim = std::max(aim, v.pos.y + 20), want = want * 0.2f;
        }
        want.y = std::clamp((aim - v.pos.y) * 0.6f, -5.f, 8.f);
        if (v.pos.y < ground + 6) want.y = std::max(want.y, 4.f);
        Vec3 dv = want - v.vel, dh{dv.x, 0, dv.z};
        float most = 7 * dt;
        if (dh.Flat() > most) dh = dh * (most / dh.Flat());
        Vec3 before = v.vel;
        v.vel = {v.vel.x + dh.x, v.vel.y + std::clamp(dv.y, -6 * dt, 6 * dt), v.vel.z + dh.z};
        Vec3 next = v.pos + v.vel * dt;
        // never through anything: stop, and up
        Vec3 step = next - v.pos;
        float length = step.Length();
        if (length > 0.01f && guest.Ray(v.pos, next + step * (4 / length), 1 | 2).hit) v.vel = {0, 4, 0}, next = v.pos + Vec3{0, 4 * dt, 0};
        // the nose: at the prey while shooting, else the way it flies
        float yaw = v.yaw;
        if (face) yaw = std::atan2(look.x - v.pos.x, look.z - v.pos.z);
        else if (moving > 4) yaw = std::atan2(v.vel.x, v.vel.z);
        else if (far > 1) yaw = std::atan2(to.x, to.z);
        float turn = std::clamp(Turn(yaw - v.yaw), -1.1f * dt, 1.1f * dt);
        v.yaw = Turn(v.yaw + turn);
        // leaning: nose down to speed up and the faster it goes, over into a turn
        Vec3 f{std::sin(v.yaw), 0, std::cos(v.yaw)};
        float ahead = v.vel.x * f.x + v.vel.z * f.z, push = ((v.vel.x - before.x) * f.x + (v.vel.z - before.z) * f.z) / std::max(dt, 0.001f);
        float pitch = kNoseDown * std::clamp(0.008f * ahead + 0.03f * push, -0.3f, 0.32f);
        float roll = kBankLeft * std::clamp(turn / std::max(dt, 0.001f) * moving * 0.035f, -0.5f, 0.5f);
        v.pitch += std::clamp(pitch - v.pitch, -0.9f * dt, 0.9f * dt);
        v.roll += std::clamp(roll - v.roll, -1.2f * dt, 1.2f * dt);
        v.pos = next;
        Rockets(p, v, prey, now);
        if (!v.parts.empty()) v.parts[0]->dirty |= 1;
        b.pos = v.pos, b.vel = v.vel, b.yaw = Turn(-v.yaw);
        b.ghost->dirty |= 4;
    }
    static constexpr float kNoseDown = 1, kBankLeft = -1;  // the signs of pitch and roll that tilt it so
    // ---- a bot at a helicopter's gun

    // The vehicle's own axes in the world, as EulerQ sends its attitude: heading, then roll, then pitch.
    static void Axes(const Vehicle& v, Vec3& ahead, Vec3& left, Vec3& up) {
        float ca = std::cos(v.yaw), sa = std::sin(v.yaw), cb = std::cos(v.roll), sb = std::sin(v.roll);
        float cc = std::cos(Turn(v.pitch)), sc = std::sin(Turn(v.pitch));
        auto turn = [&](Vec3 e) { return Vec3{ca * e.x + sa * e.z, e.y, -sa * e.x + ca * e.z}; };
        ahead = turn({sb * sc, -cb * sc, cc}), left = turn({cb, sb, 0}), up = turn({-sb * cc, cb * cc, sc});
    }
    static float Dot(const Vec3& a, const Vec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
    // A component's frame as the client last drew it (its cached world matrix, rows: x, y, z, place), if it looks sane.
    bool Frame(uint32_t c, const Vehicle& v, Vec3 (&m)[4]) const {
        for (int r = 0; r < 4; r++) m[r] = {RF(c + 4 + 16 * r), RF(c + 8 + 16 * r), RF(c + 12 + 16 * r)};
        for (int r = 0; r < 3; r++)
            if (!(std::fabs(m[r].Length() - 1) < 0.05f)) return false;
        return (m[3] - v.pos).Length() < 25;
    }

    // Which joints aim a gunner's gun: those with limits (a free one swings a mount), or else the first about that axis.
    // A part may hold more than one gun, each on its own joints.
    static bool Aims(const Seat& seat, const Seat::Joint& j) {
        if (j.axis > 1) return false;
        bool limited = false;
        int first = -1;
        for (size_t k = 0; k < seat.joints.size(); k++) {
            const Seat::Joint& o = seat.joints[k];
            if (o.axis != j.axis) continue;
            if (o.hi - o.lo < 6) limited = true;
            if (first < 0) first = int(k);
        }
        return limited ? j.hi - j.lo < 6 : first == int(&j - seat.joints.data());
    }
    // The angle a joint wants to point at a place: by how far that is off in the joint's frame as drawn, from the angle
    // drawn; from the vehicle's axes if the client has not drawn it.
    float Want(const Seat::Joint& j, const Vehicle& v, const Vec3& from, const Vec3& to) const {
        Vec3 m[4];
        // until its first sample is drawn, a joint's angle is whatever was in that memory before
        float drawn = j.c && R32(j.c + 0xF4) ? RF(R32(j.c + 0xF4) + 0xC) : 1e9f;
        if (std::fabs(drawn) < 7 && Frame(j.c, v, m)) {
            // The client draws the helicopter a little behind where it is now, and the angle sent now is drawn later,
            // with it where it is now: so from where it will be, and less its turn meanwhile.
            Vec3 root[4], shift;
            float turn = 0;
            if (!Fixed(v.type) && Frame(R32(v.obj + 0x100), v, root)) shift = v.pos - root[3], turn = Turn(v.yaw - std::atan2(root[2].x, root[2].z));
            Vec3 d = to - (m[3] + shift);
            float x = Dot(d, m[0]), y = Dot(d, m[1]), z = Dot(d, m[2]);
            return Turn(drawn + (j.axis == 1 ? std::atan2(x, z) - turn : std::atan2(-y, std::sqrt(x * x + z * z))));
        }
        Vec3 ahead, left, up;
        Axes(v, ahead, left, up);
        Vec3 d = to - from;
        float x = Dot(d, left), y = Dot(d, up), z = Dot(d, ahead);
        return j.axis == 1 ? std::atan2(x, z) : std::atan2(-y, std::sqrt(x * x + z * z));
    }
    bool InArc(const Seat& seat, const Vehicle& v, const Vec3& from, const Vec3& to) const {
        for (const Seat::Joint& j : seat.joints) {
            if (!Aims(seat, j)) continue;
            float want = Want(j, v, from, to);
            if (want < j.lo - 0.08f || want > j.hi + 0.08f) return false;
        }
        return true;
    }

    // A gunner gone from his gun: it stops where it is, still, and silent, and the client is told once more.
    static void StillGun(Vehicle& v, int seat_index) {
        if (seat_index < 0 || size_t(seat_index) >= v.seats.size()) return;
        Seat& seat = v.seats[size_t(seat_index)];
        if (!seat.gun) return;
        seat.firing = false, seat.target = -1;
        for (Seat::Joint& j : seat.joints) j.rate = 0;
        if (seat.part >= 0 && size_t(seat.part) < v.parts.size()) v.parts[size_t(seat.part)]->dirty |= 1;
    }

    // An open seat faces its door: where the client sits a soldier in it and which way the seat turns him, measured once,
    // then carried on the vehicle as it is now. False until then.
    bool Doorway(const Player& p, Vehicle& v, Seat& seat, Vec3& at, Vec3& out) {
        uint32_t soldier = SoldierOf(p), list = soldier ? R32(soldier + 8 + 0xAC) : 0, part = list ? R32(list) : 0;
        // once, when the client has drawn him in the seat a while (it draws a little behind), both as it draws them
        uint32_t parent = soldier ? R32(soldier + 0x88) : 0, g = parent ? parent + 0x14 : 0;
        if (!seat.turned && part && g && !(R8(g + 0x90) & 1) && v.obj && R32(v.obj + 0x100) && Now() - p.body->seated_at > 0.5) {
            uint32_t sm = Matrix(part), vm = Matrix(R32(v.obj + 0x100)), gm = ParentMatrix(g);
            Vec3 at_soldier{RF(sm + 48), RF(sm + 52), RF(sm + 56)}, at_vehicle{RF(vm + 48), RF(vm + 52), RF(vm + 56)};
            Vec3 x{RF(vm), RF(vm + 4), RF(vm + 8)}, y{RF(vm + 16), RF(vm + 20), RF(vm + 24)}, z{RF(vm + 32), RF(vm + 36), RF(vm + 40)};
            Vec3 r[4];  // the frame his aim is taken in: his movement's parent, the seat
            for (int k = 0; k < 4; k++) r[k] = {RF(gm + 16 * k), RF(gm + 4 + 16 * k), RF(gm + 8 + 16 * k)};
            bool unit = std::fabs(x.Length() - 1) < 0.05f && std::fabs(z.Length() - 1) < 0.05f;
            for (int k = 0; k < 3; k++) unit = unit && std::fabs(r[k].Length() - 1) < 0.05f;
            if (unit && (r[3] - at_vehicle).Length() < 4 && (at_soldier - r[3]).Length() < 2) {
                Vec3 rel = at_soldier - at_vehicle;
                seat.placed = seat.turned = true, seat.side = Dot(rel, x), seat.high = Dot(rel, y), seat.fore = Dot(rel, z);
                for (int k = 0; k < 3; k++) seat.rows[k] = {Dot(r[k], x), Dot(r[k], y), Dot(r[k], z)};
            }
        }
        if (!seat.placed || !seat.turned) return false;
        Vec3 ahead, left, up;
        Axes(v, ahead, left, up);
        at = v.pos + left * seat.side + up * seat.high + ahead * seat.fore;
        Vec3 facing = left * seat.rows[2].x + ahead * seat.rows[2].z;  // the seat faces its door
        if (facing.Length() < 0.5f) return false;
        out = facing * (1 / facing.Length());
        return true;
    }
    // A passenger in an open seat shoots his own gun from there, as he would on foot: in a helicopter only out of his door,
    // on the ground (the back of a jeep, a pickup's bed) all round.
    void Passenger(Player& p, Vehicle& v, double now, float dt) {
        Mind& m = p.mind;
        Body& b = *p.body;
        const Gun& gun = GunOf(p);
        Player* enemy = m.target >= 0 && players_[size_t(m.target)].Alive() ? &players_[size_t(m.target)] : nullptr;
        if (!enemy) m.target = -1;
        Vec3 seat_at, out;
        bool door = Doorway(p, v, v.seats[size_t(b.seat)], seat_at, out);
        bool fighting = enemy && now - m.last_seen < 0.5 && now - m.seen_since > 0.35;
        b.pose = 0;
        float yaw = b.yaw, pitch = 0;
        bool clear = false;  // out of his door, not through the cabin
        if (fighting) {
            Vec3 from = door ? seat_at + Vec3{0, 0.6f, 0} : Eye(b);
            Vec3 d = PreyAt(*enemy) + Vec3{0, enemy->body->vehicle ? 1.f : 1.15f, 0} - from;
            yaw = std::atan2(-d.x, d.z) + m.error_yaw;
            pitch = kPitchUp * std::atan2(d.y, std::max(0.1f, d.Flat())) + m.error_pitch;
            clear = door && (!Aircraft(v.type) || Dot(d, out) > 0.35f * d.Length());
        }
        float turn = Turn(yaw - b.yaw), most = 6.f * dt;
        b.yaw = Turn(b.yaw + std::clamp(turn, -most, most));
        b.pitch += std::clamp(pitch - b.pitch, -3 * dt, 3 * dt);
        const Seat& seat = v.seats[size_t(b.seat)];
        b.seat_aim = seat.turned;
        if (seat.turned) {  // where he looks, in the seat's frame as it is now: the vehicle's, turned as the seat is
            Vec3 ahead, left, up, d{-std::sin(b.yaw) * std::cos(b.pitch), std::sin(b.pitch / kPitchUp), std::cos(b.yaw) * std::cos(b.pitch)};
            Axes(v, ahead, left, up);
            Vec3 g[3];
            for (int k = 0; k < 3; k++) g[k] = left * seat.rows[k].x + up * seat.rows[k].y + ahead * seat.rows[k].z;
            float x = Dot(d, g[0]), y = Dot(d, g[1]), z = Dot(d, g[2]);
            b.seat_yaw = std::atan2(-x, z), b.seat_pitch = kPitchUp * std::atan2(y, std::sqrt(x * x + z * z));
        }
        b.reload = now < m.reloaded;
        if (fighting && clear && seat.turned && now > m.reloaded + 2.2 && now > m.next_shot && std::fabs(turn) < most + 0.05f) {
            if (m.shots_left <= 0) m.shots_left = gun.burst == 1 ? 1 : gun.burst / 2 + Pick(gun.burst), Aim(p, now);
            b.shots++, m.clip--, m.shots_left--;
            m.next_shot = now + 1 / gun.rate;
            if (m.shots_left <= 0) m.next_shot += gun.burst == 1 ? Random(0, 0.5f) : Random(0.25f, 0.8f);
            if (m.clip <= 0) m.clip = gun.clip, m.reloaded = now + 0.3;
        }
        b.ghost->dirty |= 4 | 8;
    }

    void Gunner(Player& p, Vehicle& v, double now, float dt) {
        Body& b = *p.body;
        Seat& seat = v.seats[size_t(b.seat)];
        Vec3 frame[4];
        if (Fixed(v.type) && seat.weapon) {  // the client leaves the frames of a gun out of its sight as they were, or empty
            for (const Seat::Joint& j : seat.joints) Matrix(j.c);
            Matrix(seat.weapon);
        }
        bool drawn = seat.weapon && Frame(seat.weapon, v, frame);
        Vec3 muzzle = drawn ? frame[3] : v.pos;
        const VehicleGun* kind = Fixed(v.type) ? FixedGun(v) : nullptr;
        const float range = kind ? kind->range : 220;
        if (now > seat.next_look) {  // the nearest of the other side it can see
            seat.next_look = now + 0.4;
            int found = -1;
            float best = 1e9f;
            for (const Player& o : players_) {
                if (o.team == p.team || !o.Alive()) continue;
                const Vehicle* on = o.body->vehicle;
                if (seat.missile >= 0 && (!on || Fixed(on->type) || (seat.seeks ? !Airborne(*on) : Aircraft(on->type)))) continue;
                Vec3 at = PreyAt(o) + Vec3{0, on ? 1.f : 1.2f, 0};
                float far = (at - muzzle).Length();
                if (far > range || far < 3 || !InArc(seat, v, muzzle, at)) continue;
                Vec3 d = (at - muzzle) * (1 / far);
                if (guest.Ray(muzzle + d * 2, at, 1 | 2).hit) continue;
                Guest::Hit h = guest.Ray(muzzle + d * 2, at, Guest::kAll & ~Guest::kSoldiers);  // another vehicle in the way
                if (h.hit && h.entity != v.obj + 4 && !(o.body->vehicle && h.entity == o.body->vehicle->obj + 4)) continue;
                float score = far * (&o - players_.data() == seat.target ? 0.7f : 1.f);
                if (seat.missile < 0 && o.body->vehicle && Armoured(o.body->vehicle->type)) score *= 4;  // his rounds do little to armour
                if (score < best) best = score, found = int(&o - players_.data());
            }
            seat.target = found;
        }
        Player* prey = seat.target >= 0 && players_[size_t(seat.target)].Alive() ? &players_[size_t(seat.target)] : nullptr;
        Vec3 ahead, left, up;
        Axes(v, ahead, left, up);
        Vec3 aim = muzzle + ahead * 50 - up * 8;  // nobody: ahead and a little down
        if (prey) {
            Vec3 at = PreyAt(*prey) + Vec3{0, prey->body->vehicle ? 1.f : 1.2f, 0};
            Vec3 vel = prey->body->vehicle ? Motion(*prey->body->vehicle) : prey->bot ? prey->body->vel : prey->body->pace;
            bool shells = kind && kind->blast > 0;  // slow, and they drop: aimed at his feet, and that much higher
            float speed = seat.missile >= 0 ? 110.f : shells ? 57.f : 900.f, flight = (at - muzzle).Length() / speed;
            aim = at + vel * flight;  // the rounds keep nothing of the helicopter's speed
            if (shells) aim.y += 4.9f * flight * flight - 0.9f;
        }
        // Each aiming joint turns toward the aim, as fast as a gunner turns it; one about z spins the barrels.
        float off = 0;
        for (Seat::Joint& j : seat.joints) {
            if (j.axis == 2) {
                j.rate = seat.firing ? 40.f : 0.f;
                j.angle = Turn(j.angle + j.rate * dt);
                continue;
            }
            if (!Aims(seat, j)) continue;
            float want = std::clamp(Want(j, v, muzzle, aim), j.lo, j.hi);
            float step = std::clamp(Turn(want - j.angle), -2.5f * dt, 2.5f * dt);
            j.angle = Turn(j.angle + step);
            j.rate = dt > 0 ? step / dt : 0;
            off = std::max(off, std::fabs(Turn(want - j.angle)));
        }
        if (prey && drawn) {  // on target as drawn: the gun's ahead along the aim
            Vec3 d = aim - muzzle;
            float far = d.Length(), along = Dot(d, frame[2]) / std::max(far, 0.1f);
            bool on = along > std::cos(0.05f + 3.f / std::max(far, 1.f)) && off < 0.12f;
            if (seat.missile >= 0) {
                if (on && now > seat.next_shot) {
                    FireMissile(p, seat, muzzle + frame[2] * 1.5f, d * (1 / std::max(0.1f, far)));
                    seat.shots++, seat.next_shot = now + kind->interval;
                }
            } else if (on && !seat.firing && now > seat.next_shot) seat.firing = true, seat.next_shot = now + Random(1.2f, 2.f);  // a burst
            else if (seat.firing && (!on || now > seat.next_shot)) seat.firing = false, seat.next_shot = now + Random(0.6f, 1.1f);
        } else {
            seat.firing = false;
        }
        if (seat.firing && seat.weapon && !Held(seat.weapon) && now > seat.next_round) {  // a gun that counts its rounds
            uint32_t logic = FireLogic(seat.weapon);
            float rpm = logic ? std::max(RF(logic + 0x78), RF(logic + 0x94)) : 0;
            seat.shots++, seat.next_round = now + 60.0 / (rpm > 60 && rpm < 3000 ? rpm : 600);
        }
        if (seat.part >= 0 && size_t(seat.part) < v.parts.size()) v.parts[size_t(seat.part)]->dirty |= 1;
        b.pos = v.pos;
    }

    void Spin(Vehicle& v, float dt) {  // the blades turn on
        v.blades = Turn(v.blades + v.rotor * 450 * kRpm * dt);
    }

    // whom a pilot goes for: the nearest of the other side it can see, on foot or driving, not in the air
    void Hunt(Player& p, Vehicle& v, double now) {
        if (now < v.next_hunt) return;
        v.next_hunt = now + 0.5;
        float best = 1e9f;
        int found = -1;
        for (Player& o : players_) {
            if (!o.Alive() || o.team == p.team || (o.body->vehicle && Aircraft(o.body->vehicle->type))) continue;
            Vec3 at = PreyAt(o);
            float far = (at - v.pos).Flat();
            if (far > 320) continue;
            float value = far * (o.slot == v.prey ? 0.6f : 1.f) * (o.body->vehicle ? 0.7f : 1.f);
            if (value >= best) continue;
            Guest::Hit h = guest.Ray(v.pos - Vec3{0, 1.5f, 0}, at + Vec3{0, 1.2f, 0}, 1 | 2);
            if (h.hit && (h.at - at).Length() > 3) continue;
            best = value, found = o.slot;
        }
        if (found >= 0) {
            Vec3 at = PreyAt(players_[size_t(found)]);
            v.prey_vel = found == v.prey && now - v.prey_was_at < 1.5 ? (at - v.prey_was) * (1 / float(now - v.prey_was_at)) : Vec3{};
            if (v.prey_vel.Length() > 30) v.prey_vel = {};
            v.prey = found, v.prey_seen = now, v.prey_was = at, v.prey_was_at = now;
        } else if (now - v.prey_seen > 4) {
            v.prey = -1;
        }
    }

    // a helicopter's rockets: how many a second its pods fire between them (the weapon router's rate), the damage and the
    // reach of one's blast (the heavy pods of the Hind, the Black Hawk and the WZ-9, the light ones of the Littlebird)
    struct Pods {
        float rate, damage, radius;
    };
    static Pods PodsOf(const std::string& record) {
        if (record.find("Littlebird") != std::string::npos) return {3, 60, 8};
        if (record.find("Apache") != std::string::npos) return {2.5f, 90, 9};
        if (record.find("Tiger") != std::string::npos) return {1, 90, 9};
        return {1.5f, 110, 10};
    }
    // rockets from the pods in turn while the nose is on the prey
    void Rockets(Player& p, Vehicle& v, Player* prey, double now) {
        if (!prey || v.pods.empty() || v.rocket_templ < 0 || now < v.next_rocket || now < v.run_until || now - v.prey_seen > 0.6) return;
        constexpr float kRocket = 200;  // m/s
        Vec3 at = PreyAt(*prey), d = at - v.pos;
        float flat = d.Flat(), far = d.Length();
        if (flat < 60 || flat > 250) return;
        if (std::fabs(Turn(std::atan2(d.x, d.z) - v.yaw)) > 0.1f + 8 / flat) return;
        size_t k = size_t(v.pod++) % v.pods.size();
        const Vec3& pod = v.pods[k];
        Vec3 f{std::sin(v.yaw), 0, std::cos(v.yaw)}, left{f.z, 0, -f.x};
        Vec3 from = v.pos + left * pod.x + Vec3{0, pod.y, 0} + f * pod.z;
        Vec3 lead = v.prey_vel;  // as seen from here: the same for a bot and the player
        Vec3 aim = at + lead * (far / kRocket) + Vec3{Random(-3, 3), 0.6f, Random(-3, 3)}, dir = aim - from;
        dir = dir * (1 / std::max(0.1f, dir.Length()));
        Pods pods = PodsOf(v.record);
        Launch(kMissile, v.rocket_templ, p.slot, from + dir * 6, dir * kRocket, pods.damage, pods.radius, 0);  // clear of its own nose
        v.pod_shots[k]++;
        v.next_rocket = now + 1 / pods.rate;
    }

    // The vehicle at a spot on the ground, tilted as the ground is.
    // What a vehicle at height y stands on at a point, `rest` above it: not a roof or a beam it passes below.
    float Under(float x, float z, float y, float rest) {
        constexpr uint32_t kGround = 1 | 2;  // the land and what is built on it, no vehicles or soldiers
        float land = y - rest;
        Guest::Hit h = guest.Ray({x, y + 4, z}, {x, y - 30, z}, kGround);
        if (h.hit && h.at.y > land + 2)
            if (Guest::Hit low = guest.Ray({x, land + 2, z}, {x, land - 1.4f, z}, kGround); low.hit) h = low;
        return h.hit ? h.at.y : y;
    }
    void Place(Vehicle& v, const Vec3& at) {
        auto height = [&](float x, float z) { return Under(x, z, at.y, v.rest); };
        Vec3 f{std::sin(v.yaw), 0, std::cos(v.yaw)}, r{f.z, 0, -f.x};
        float centre = height(at.x, at.z);
        for (float d : {0.5f, -0.5f, 1.f, -1.f})  // over a gap between two beams: it rests on them
            if (centre > at.y - v.rest - 1.2f) break;
            else if (float h = height(at.x + f.x * d, at.z + f.z * d); h > centre + 1.2f && std::fabs(h - (at.y - v.rest)) < 1.4f) centre = h;
        auto near = [centre](float h) { return std::fabs(h - centre) > 1.2f ? centre : h; };  // a wall or a drop: not the ground it stands on
        float front = near(height(at.x + f.x * 2, at.z + f.z * 2)), back = near(height(at.x - f.x * 2, at.z - f.z * 2));
        float right = near(height(at.x + r.x * 1.2f, at.z + r.z * 1.2f)), left = near(height(at.x - r.x * 1.2f, at.z - r.z * 1.2f));
        v.pos = {at.x, (centre * 2 + front + back + left + right) / 6 + v.rest, at.z};
        v.pitch = std::atan2(back - front, 4.f);  // TODO: sign checked by eye
        v.roll = std::atan2(right - left, 2.4f);
        if (!v.parts.empty()) v.parts[0]->dirty |= 1;
    }

    void GetOutBot(Player& p, double now) {
        Body& b = *p.body;
        Vehicle& v = *b.vehicle;
        v.seats[size_t(b.seat)].rider = -1;
        StillGun(v, b.seat);
        if (b.seat > 0) p.mind.flag_until = 0;  // its way was from where it got in
        if (b.seat == 0 && !Aircraft(v.type)) v.speed = 0, v.vel = {};
        if (!v.parts.empty()) v.parts[0]->dirty |= 1;  // a last sample, still
        Vec3 side{std::cos(v.yaw), 0, -std::sin(v.yaw)}, back{-std::sin(v.yaw), 0, -std::cos(v.yaw)};
        float out = b.seat % 2 ? -3.2f : 3.2f;
        b.pos = guest.Ground(v.pos + side * out + back * (float(b.seat / 2) * 2.5f) + Vec3{0, 2, 0}, 0);
        if (const Landing* l = Boat(v.type) ? Moored(v) : nullptr) {  // onto the shore, not beside each other in the water
            b.pos = l->foot;
            for (int i = 0; i < 8; i++) {
                float a = Random(0, 6.283f), r = Random(1, 2.4f);
                Vec3 at = l->foot + Vec3{std::sin(a) * r, 0, std::cos(a) * r};
                if (!nav.Step(l->foot, at)) continue;
                b.pos = at;
                break;
            }
        }
        if (Fixed(v.type)) b.pos = v.stand;
        b.vehicle = nullptr, b.seat = -1, b.seated = false, b.outside = false, b.seat_aim = false;
        b.ghost->dirty |= 4;
        p.mind.path.clear(), p.mind.wants_path = true, p.mind.next_car = now + 20;
    }

    // Bots' seats as the client takes them: in once the soldier is attached to the seat, out once he is in the world.
    void Riders() {
        uint32_t root = R32(guest.World() + 0x48);
        for (Player& p : players_) {
            if (!p.bot || !p.Alive()) continue;
            Body& b = *p.body;
            uint32_t s = SoldierOf(p);
            if (!s) continue;
            uint32_t on = R32(s + 0x88);
            if (b.vehicle && !b.seated) {
                const Ghost* sim = b.vehicle->seats[size_t(b.seat)].sim;
                uint32_t net = link.Known(sim) ? guest.Net(sim->id) : 0;
                if (net && (on == net || on == net + 0x14)) b.seated = true, b.seated_at = Now(), possession_->dirty |= 1u << p.slot;
            } else if (!b.outside && on == root) {
                b.outside = true, possession_->dirty |= 1u << p.slot;
            }
        }
    }

    uint32_t PlayerObject(const Player& p) {
        uint32_t net = guest.Net(link.Ref(p.ghost));
        return net ? net - 0x60 : 0;
    }
    // a game object's world matrix, brought up to date first (1228FA, esi = the object): rows x, y, z and the position
    uint32_t ParentMatrix(uint32_t object) {
        uint32_t esi = guest.ctx->esi;
        guest.ctx->esi = object;
        uint32_t m = CallGuest(*guest.ctx, 0x1228FA, {});
        guest.ctx->esi = esi;
        return m;
    }
    // the client's matrix of a component: rows x, y, z and the position
    uint32_t Matrix(uint32_t component) {
        uint32_t ecx = guest.ctx->ecx;
        guest.ctx->ecx = component;
        uint32_t m = CallGuest(*guest.ctx, 0x181303, {});
        guest.ctx->ecx = ecx;
        return m;
    }
    // where the client has a vehicle: its rigid body when it simulates it, else what it draws
    void ReadVehicle(Vehicle& v) {
        uint32_t root = R32(v.obj + 0x100), m = Matrix(root);
        float x0 = RF(m), x1 = RF(m + 4), x2 = RF(m + 8), n1 = RF(m + 20), f1 = RF(m + 36);
        v.yaw = std::atan2(-x2, x0), v.roll = std::asin(std::clamp(x1, -1.f, 1.f)), v.pitch = std::atan2(-f1, n1);
        uint32_t actor = R32(root + 0x8C), body = actor ? R32(actor + 0xBC) : 0;
        v.pos = body ? Vec3{RF(body + 0x34), RF(body + 0x38), RF(body + 0x3C)} : Vec3{RF(m + 48), RF(m + 52), RF(m + 56)};
    }

    void Ride(Player& me, double now) {
        uint32_t buttons = game::g_play_buttons, pressed = buttons & ~last_buttons_;
        last_buttons_ = buttons;
        if (!me.Alive() || players_.empty()) return;
        Body& b = *me.body;
        uint32_t soldier = LocalSoldier(), player = PlayerObject(me), c = guest.Connection();
        if (!soldier || !player || !c) return;
        switch (ride_) {
        case kOnFoot:
            if (pressed & kInteract) GetIn(me);
            break;
        case kGetIn: {
            Seat& seat = b.vehicle->seats[size_t(b.seat)];
            if (!b.seated && link.Known(seat.sim)) {
                uint32_t parent = R32(soldier + 0x88), sim = guest.Net(seat.sim->id);
                if (parent && (parent == sim || parent == sim + 0x14)) b.seated = true, possession_->dirty |= 1u << me.slot;
            }
            if (b.seated && R32(player + 0x88) == b.vehicle->obj && R32(player + 0x8C) == uint32_t(b.seat)) {
                if (seat.open) ride_ = kDriving;
                else ride_ = kGrant, grant_ = true, next_grant_ = 0;
            }
            break;
        }
        case kGrant:
            if (R32(c + 0x84C) == b.vehicle->obj) {
                ride_ = kDriving, grant_ = false;
                if (b.seat == 0) b.vehicle->human = true;
                if (!b.vehicle->seats[size_t(b.seat)].open) StartEngine(*b.vehicle);
            }
            break;
        case kDriving: {
            Vehicle& v = *b.vehicle;
            if (!v.seats[size_t(b.seat)].open) {  // at the controls: the client moves it (in a seat of his own he only rides)
                if (!Fixed(v.type)) ReadVehicle(v);
                if (!v.parts.empty() && !Fixed(v.type)) v.parts[0]->dirty |= 1;  // what the vehicle goes back to when the client lets go of it
            }
            b.pos = Fixed(v.type) ? v.stand : v.pos;
            // a Stinger's trigger does nothing in the client: it leaves the missile to the server
            if (Fixed(v.type) && v.seats[0].seeks && (buttons & 0x100) && now > v.next_rocket) {
                Vec3 frame[4];
                if (Matrix(v.seats[0].weapon); Frame(v.seats[0].weapon, v, frame)) {
                    v.next_rocket = now + 4;
                    FireMissile(me, v.seats[0], frame[3] + frame[2] * 1.5f, frame[2]);
                }
            }
            if (pressed & kInteract) GetOut(me);
            break;
        }
        case kGetOut:
            if (!b.outside) {
                if (R32(soldier + 0x88) == R32(guest.World() + 0x48)) b.outside = true, possession_->dirty |= 1u << me.slot;
            } else if (R32(player + 0x88) == soldier + 8) {
                ride_ = kOnFoot, next_correction_ = 0;
            }
            break;
        }
        if (ride_ == kOnFoot && !b.kept.empty() && (R8(soldier + 0xCC) & 1)) {  // the client runs the soldier again
            Magazines(soldier, &b.kept);
            b.kept.clear();
        }
    }

    // The engine's state comes with the correction that gives the player the vehicle, which sends none: start it
    // here (physics actor +0xD8: 0 off, 3 starting, 4 running; +0xDC the time left to start).
    void StartEngine(Vehicle& v) {
        std::function<void(uint32_t)> visit = [&](uint32_t c) {
            uint32_t actor = R32(c) == 0x4174F8 ? R32(c + 0x8C) : 0;
            if (actor && R32(actor + 0xD8) != 3 && R32(actor + 0xD8) != 4) W32(actor + 0xD8, 3), W32(actor + 0xDC, 0);
            for (uint32_t k = 0; k < R8(c + 0x74); k++) visit(R32(R32(c + 0x70) + 4 * k));
        };
        visit(R32(v.obj + 0x100));
    }

    void GetIn(Player& me) {
        Body& b = *me.body;
        Vehicle* best = nullptr;
        float nearest = 9;  // from the vehicle's middle: a tank is long
        for (auto& owned : vehicles_) {
            Vehicle& v = *owned;
            if (!v.obj || v.seats.empty() || v.health <= 0 || v.gone) continue;
            uint32_t m = Matrix(R32(v.obj + 0x100));
            float d = (Vec3{RF(m + 48), RF(m + 52), RF(m + 56)} - b.pos).Length();
            if (Fixed(v.type)) {  // not one that is manned, and a vehicle at arm's length before a gun
                if (d > 3 || v.seats[0].rider >= 0 || !link.Known(v.seats[0].sim)) continue;
                d += 1.5f;
            }
            if (d < nearest) nearest = d, best = &v;
        }
        if (!best) return;
        for (size_t i = 0; i < best->seats.size(); i++) {
            Seat& seat = best->seats[i];
            if (seat.rider >= 0 || !link.Known(seat.sim)) continue;
            // a gun seat of a vehicle a bot drives would hand the player the whole vehicle
            if (i > 0 && !seat.open && best->seats[0].rider >= 0) continue;
            seat.rider = me.slot;
            b.vehicle = best, b.seat = int(i), b.seated = false;
            b.ghost->dirty |= 4;
            ride_ = kGetIn, release_ = true;
            b.kept = Magazines(LocalSoldier());
            if (Aircraft(best->type) && i == 0) best->taken_at = Now(), Recruit(me, *best, Now());  // bots man his guns
            return;
        }
    }

    void GetOut(Player& me) {
        Body& b = *me.body;
        Vehicle& v = *b.vehicle;
        v.seats[size_t(b.seat)].rider = -1;
        Vec3 side{std::cos(v.yaw), 0, -std::sin(v.yaw)};  // the vehicle's left
        b.pos = guest.Ground(v.pos + side * 3.5f + Vec3{0, 3, 0}, 0);
        if (Aircraft(v.type) && v.pos.y - b.pos.y > 4) b.pos = v.pos + side * 3.5f - Vec3{0, 1, 0};  // in the air: he falls from there
        if (Fixed(v.type)) b.pos = v.stand, StillGun(v, 0);
        b.paced = b.pos, b.pace = {};  // put there, not moved
        b.vehicle = nullptr, b.seat = -1, b.seated = false, b.outside = false;
        b.ghost->dirty |= 4;
        ride_ = kGetOut, release_ = true;
    }

    void ReadVehicles() {
        vehicle_templ_.clear();
        std::map<uint32_t, std::string> names;
        for (std::string_view full : kVehicleNames) {
            std::string record(full.substr(full.find(':') + 1));
            names[ResHash(full)] = record;
            names.emplace(ResHash(record), record + " (by record)");
        }
        uint32_t list = R32(0x45C484);
        if (!list) return;
        uint32_t begin = R32(list + 0x28), end = R32(list + 0x2C);
        for (uint32_t i = 0; begin + 4 * i < end && i < 256; i++) {
            uint32_t e = R32(begin + 4 * i);
            if (!e || R32(e + 0xC) != i || !R32(e)) continue;
            uint32_t type = R32(R32(e) + 0x28);
            auto it = names.find(R32(e + 8));
            if (it == names.end() || type < 3 || type > 0xD) continue;
            std::string record = it->second;
            if (size_t at = record.find(" (by record)"); at != std::string::npos) record.resize(at);
            vehicle_templ_[record] = int(i), vehicle_type_[int(i)] = int(type);
        }
    }

    void MakeVehicles() {
        std::vector<std::pair<Vec3, int>> taken;  // where each stands, and its type
        int turn[2] = {};
        for (VehicleSpot s : ctf_ ? CtfVehicles(level_) : VehicleSpots(level_)) {
            if (ctf_ && s.x == 0 && s.z == 0) {  // near where its side starts, not round its flag
                const Vec3& at = kCtf[level_][s.team].start[turn[s.team]++ % 3].pos;
                s.x = at.x, s.z = at.z;
            }
            auto it = vehicle_templ_.find(s.record);
            if (it == vehicle_templ_.end()) {
                continue;
            }
            int type = vehicle_type_[it->second];
            Vec3 at;
            float yaw = 0;
            bool found = false;
            if (Boat(type))  // at its landing, along the shore
                for (const Landing& l : Landings(level_)) {
                    Vec3 p{l.x, 0, l.z};
                    if (found || (p - Vec3{s.x, 0, s.z}).Flat() > 2 || std::any_of(taken.begin(), taken.end(), [&](const auto& t) { return (t.first - p).Flat() < 18; })) continue;
                    if (Fits(type, p, l.yaw) || Fits(type, p, l.yaw, true)) found = true, at = p, yaw = l.yaw;
                }
            if (!found && !FindRoom(type, s, taken, at, yaw)) {
                continue;
            }
            taken.push_back({at, type});
            Vehicle* v = vehicles_.emplace_back(std::make_unique<Vehicle>()).get();
            v->record = s.record, v->templ = it->second, v->team = s.team, v->type = type;
            v->pos = v->home = at;
            v->yaw = v->home_yaw = yaw;
            MakeVehicleGhost(*v);
        }
        for (const GunSpot& s : GunSpots(level_, ctf_)) {
            auto it = vehicle_templ_.find(s.record);
            if (it == vehicle_templ_.end()) continue;
            Guest::Hit h = guest.Ray({s.x, s.y + 1.5f, s.z}, {s.x, s.y - 3, s.z}, 1 | 2);
            Vehicle* v = vehicles_.emplace_back(std::make_unique<Vehicle>()).get();
            v->record = s.record, v->templ = it->second, v->team = -1, v->type = vehicle_type_[it->second];
            Vec3 at{s.x, h.hit ? h.at.y : s.y, s.z}, back{-std::sin(s.yaw), 0, -std::cos(s.yaw)};
            v->stand = guest.Ground(at + back * 1.3f, 1.2f);
            v->pos = v->home = at - Vec3{0, kGunLift, 0};
            v->yaw = v->home_yaw = s.yaw;
            MakeVehicleGhost(*v);
        }
    }
    static constexpr float kGunLift = 1.5f;  // the client draws a fixed gun this much above the place it is given

    // Somewhere for a vehicle to stand: near its spot if it has one, else around its side's base on the side that
    // faces the middle of the map; facing the middle.
    bool FindRoom(int type, const VehicleSpot& s, const std::vector<std::pair<Vec3, int>>& taken, Vec3& at, float& yaw) {
        std::vector<FlagSpot> flags;
        if (!ctf_) flags = kLevels[level_].flags;
        else
            for (int t = 0; t < 2; t++) {
                flags.push_back({"", kCtf[level_][t].stand, t, true});
                for (const FlagSpot& f : kCtf[level_][t].start) flags.push_back({f.name, f.pos, t, false});
            }
        Vec3 base{}, middle{};
        int n = 0;
        for (const FlagSpot& f : flags) {
            if (f.base && f.owner == s.team) base = f.pos;
            if (!f.base) middle = middle + f.pos, n++;
        }
        if (n) middle = middle * (1.f / float(n));
        bool boat = type == 0xC, air = Aircraft(type);
        struct Try {
            Vec3 at;
            float score;
        };
        std::vector<Try> tries;
        Vec3 toward = middle - base;
        float ahead = std::atan2(toward.x, toward.z);
        if (s.x != 0 || s.z != 0) {
            for (float r = 0; r <= 36; r += 3)
                for (int k = 0; k < (r == 0 ? 1 : 12); k++) {
                    float a = float(k) * 0.5235988f;
                    tries.push_back({{s.x + std::sin(a) * r, 0, s.z + std::cos(a) * r}, r});
                }
        }
        float from = boat ? 25.f : 18.f, to = boat ? 600.f : air ? 140.f : 110.f, step = boat ? 15.f : 6.f;
        for (float r = from; r <= to; r += step)
            for (int k = 0; k < 16; k++) {
                float a = float(k) * 0.3926991f, off = std::fabs(Turn(a - ahead));
                tries.push_back({{base.x + std::sin(a) * r, 0, base.z + std::cos(a) * r}, 1000 + r + off * (boat ? 10.f : 25.f)});
            }
        std::stable_sort(tries.begin(), tries.end(), [](const Try& a, const Try& b) { return a.score < b.score; });
        for (int pass = 0; pass < 2; pass++)  // the second time, rougher ground will do
        for (Try& t : tries) {
            Vec3 p = t.at;
            bool near = false;
            for (const FlagSpot& f : flags)  // the soldiers' spawn ring
                if ((f.pos - p).Flat() < (air ? 22.f : 16.f)) near = true;
            for (const auto& [q, other] : taken) {
                bool big = air || Aircraft(other);
                if ((q - p).Flat() < (big ? 22.f : boat || other == 0xC ? 18.f : 9.f)) near = true;
            }
            if (near) continue;
            Vec3 d = middle - p;
            float y = std::atan2(d.x, d.z);
            if (Fits(type, p, y, pass == 1)) {
                at = p, yaw = y;
                return true;
            }
        }
        return false;
    }

    // Level, open ground (or deep water) the size of the vehicle, nothing built over it or in its way.
    bool Fits(int type, Vec3& at, float yaw, bool rough = false) {
        bool boat = type == 0xC, air = Aircraft(type);
        float length = air ? 8.f : boat ? 7.f : type == 3 || type == 4 || type == 6 ? 4.5f : 3.f;
        float wide = air ? 8.f : boat ? 3.f : type == 3 || type == 4 || type == 6 ? 2.2f : 1.5f;
        Vec3 f{std::sin(yaw), 0, std::cos(yaw)}, r{f.z, 0, -f.x};
        float lo = 1e9f, hi = -1e9f, middle = 0;
        for (int i = -1; i <= 1; i++)
            for (int j = -1; j <= 1; j++) {
                Vec3 p = at + f * (length * float(i)) + r * (wide * float(j));
                Guest::Hit any = guest.Ray({p.x, 300, p.z}, {p.x, -150, p.z}, 1 | 2);
                if (!any.hit) return false;
                Guest::Hit land = guest.Ray({p.x, 300, p.z}, {p.x, -150, p.z}, 1);
                if (!land.hit || any.at.y > land.at.y + 0.4f) return false;  // on a roof, a crate, a bridge
                lo = std::min(lo, any.at.y), hi = std::max(hi, any.at.y);
                if (i == 0 && j == 0) middle = any.at.y;
            }
        if (boat) {
            if (hi > nav.water - (rough ? 0.8f : 1.5f)) return false;
            at.y = nav.water;
            return true;
        }
        if (lo < nav.water + 0.5f || hi - lo > (air ? 1.5f : Armoured(type) ? 1.1f : 1.4f) * (rough ? 1.8f : 1.f)) return false;
        at.y = middle;
        float pad = air ? 1.f : 1.2f;
        Vec3 corner[4] = {at + f * (length + pad) + r * (wide + pad), at + f * (length + pad) - r * (wide + pad),
                          at - f * (length + pad) - r * (wide + pad), at - f * (length + pad) + r * (wide + pad)};
        for (float h : {1.1f, 2.4f})
            for (int i = 0; i < 4; i++)
                if (guest.Ray(corner[i] + Vec3{0, h, 0}, corner[(i + 1) % 4] + Vec3{0, h, 0}, 2).hit) return false;
        if (air && guest.Ray(at + Vec3{0, 2, 0}, at + Vec3{0, 40, 0}, 1 | 2).hit) return false;  // open sky
        return true;
    }

    // ---- vehicles hurt, wrecked, made again

    static bool Aircraft(int type) { return type >= 9 && type <= 0xB; }
    // the gun a land vehicle's driver works: a tank's cannon, an APC's 30 mm
    struct VehicleGun {
        float range, interval;  // m; s between rounds
        int burst;              // rounds before a pause
        float soldier, armour, light;  // damage a round does to a soldier, a tank or APC, anything else
        float blast;            // a shell's blast radius (it does the soldiers' damage), 0 for none
    };
    static const VehicleGun* DriverGun(int type) {
        static const VehicleGun kCannon{190, 3.8f, 1, 0, 30, 60, 6.5f};
        static const VehicleGun k30mm{130, 0.22f, 5, 30, 3, 9, 0};
        switch (type) {
        case 4: return &kCannon;
        case 3: case 6: return &k30mm;
        default: return nullptr;
        }
    }
    // a fixed gun's: a machine gun, a grenade launcher or a missile launcher
    static const VehicleGun* FixedGun(const Vehicle& v) {
        static const VehicleGun kGrenades{140, 0.6f, 4, 55, 8, 15, 4.5f}, kStinger{300, 6, 1, 0, 0, 0, 0}, kAntiTank{250, 7, 1, 0, 0, 0, 0};
        if (v.seats.empty()) return &HeavyMG();
        if (v.seats[0].missile >= 0) return v.seats[0].seeks ? &kStinger : &kAntiTank;
        return v.record.find("MK19") != std::string::npos || v.record.find("Type87") != std::string::npos ? &kGrenades : &HeavyMG();
    }
    static bool Armoured(int type) { return type == 3 || type == 4 || type == 6; }
    static const VehicleGun& Minigun() {  // a helicopter gunner's: armour shrugs it off
        static const VehicleGun kGun{220, 0.07f, 12, 16, 0.15f, 4, 0};
        return kGun;
    }
    static const VehicleGun& HeavyMG() {  // a jeep's or a tank's machine gun, worked by a gunner
        static const VehicleGun kGun{180, 0.12f, 8, 22, 0.2f, 5, 0};
        return kGun;
    }
    const VehicleGun* GunInHand(const Player& p) const {  // a driver's, if he drives something armed, or a gunner's
        static const VehicleGun& kMinigun = Minigun();
        const Body* b = p.body.get();
        if (!b || !b->vehicle || b->seat < 0) return nullptr;
        if (Fixed(b->vehicle->type)) return FixedGun(*b->vehicle);
        if (b->seat == 0) return DriverGun(b->vehicle->type);
        const Seat& seat = b->vehicle->seats[size_t(b->seat)];
        return !seat.gun ? nullptr : Aircraft(b->vehicle->type) ? &kMinigun : &HeavyMG();
    }
    static float BulletDamage(int type) {
        switch (type) {
        case 8: return 2.5f;   // a car
        case 5: return 1.6f;   // a 4x4
        case 9: return 0.45f;  // the Littlebird
        case 0xA: case 0xB: return 0.3f;  // helicopters, armoured
        case 0xC: return 0.8f;  // a boat
        default: return 0.f;   // armour: bullets do nothing
        }
    }
    static float BlastFactor(int type) {
        switch (type) {
        case 4: return 0.35f;           // a tank
        case 3: case 6: return 0.5f;   // an APC
        case 0xC: return 0.65f;        // a boat
        default: return 1.f;
        }
    }
    static double RespawnDelay(int type) {
        switch (type) {
        case 4: return 45;
        case 3: case 6: case 0xC: case 0xD: return 30;
        case 9: case 0xA: case 0xB: return 60;
        default: return 20;
        }
    }
    int SideOf(const Vehicle& v) const {  // whoever is in it, else the side it belongs to
        for (const Seat& seat : v.seats)
            if (seat.rider >= 0) return players_[size_t(seat.rider)].team;
        return v.team;
    }
    bool Empty(const Vehicle& v) const {
        for (const Seat& seat : v.seats)
            if (seat.rider >= 0) return false;
        return true;
    }

    void HurtVehicle(Vehicle& v, float damage, Player* by) {
        if (v.health <= 0 || damage <= 0 || v.gone || round_over_) return;
        if (by && SideOf(v) == by->team && !Empty(v)) return;  // no harm to friends
        if (by && by->bot && v.team == by->team && Empty(v)) return;  // nor strays into its side's parked vehicles
        v.health -= damage;
        v.ghost->dirty |= 1;
        for (const Seat& seat : v.seats)  // whoever is in it knows they are under fire
            if (seat.rider >= 0 && by) {
                Player& p = players_[size_t(seat.rider)];
                p.mind.alarmed = Now();
                if (p.mind.target < 0) p.mind.target = by->slot, p.mind.seen_at = by->body->pos, p.mind.seen_since = Now();
            }
        if (v.health <= 0) WreckVehicle(v, by);
    }

    void WreckVehicle(Vehicle& v, Player* by) {
        v.health = 0, v.speed = 0;
        v.ghost->dirty |= 1;
        if (!v.parts.empty()) v.parts[0]->dirty |= 1;
        v.wreck_until = Now() + 12;
        for (Seat& seat : v.seats)
            if (seat.rider >= 0) {
                Player& p = players_[size_t(seat.rider)];
                if (p.Alive()) Kill(p, by && by != &p ? by : nullptr, {0, 1, 0});
                seat.rider = -1;
            }
        if (by && v.team >= 0 && by->team != v.team) by->score += 5, by->ghost->dirty |= 2;
    }

    // Its ghosts go: the client takes the vehicle out of the world.
    void RemoveVehicle(Vehicle& v) {
        for (Player& p : players_) {
            if (p.body && p.body->vehicle == &v) LeaveSeat(p);
            if (p.mind.car == &v) p.mind.car = nullptr, p.mind.car_seat = 0;
        }
        v.claimed = -1;
        for (Seat& seat : v.seats)
            if (seat.sim) link.Destroy(seat.sim);
        for (auto it = v.parts.rbegin(); it != v.parts.rend(); ++it) link.Destroy(*it);
        link.Destroy(v.ghost);
        v.parts.clear(), v.seats.clear();
        v.obj = 0, v.built = false, v.gone = true, v.wreck_until = 0, v.empty_since = 0;
    }

    void RespawnVehicle(Vehicle& v) {
        v.gone = false, v.respawn_at = 0;
        v.health = 100, v.speed = 0, v.fall = 0;
        v.shots = 0, v.burst = 0, v.next_shot = 0, v.stuck_since = 0, v.reverse_until = 0, v.wait_until = 0, v.human = false, v.shunned_until = 0, v.wedged = v.ledge = false;
        v.vel = {}, v.rotor = 0, v.blades = 0, v.flight = 0, v.next_rocket = 0, v.prey = -1, v.run_until = 0;
        v.landing = v.voyage_flag = -1, v.patrol_until = 0;
        v.pos = v.home, v.yaw = v.home_yaw, v.pitch = v.roll = 0;
        MakeVehicleGhost(v);
    }

    // Each tick: wrecks cleared away, vehicles made again, abandoned ones taken back, empty aircraft brought down.
    void Vehicles(double now, float dt) {
        for (Player& p : players_)
            if (!p.bot && p.Alive()) Pace(p.body->paced, p.body->pace, p.body->pos, dt);
        for (auto& owned : vehicles_) {
            Vehicle& v = *owned;
            if (v.wreck_until && now > v.wreck_until) {
                RemoveVehicle(v);
                v.respawn_at = now + RespawnDelay(v.type);
            }
            if (v.gone) {
                bool clear = true;
                for (const Player& p : players_)
                    if (p.Alive() && (p.body->pos - v.home).Length() < 5) clear = false;
                for (const auto& other : vehicles_)
                    if (other.get() != &v && !other->gone && (other->pos - v.home).Length() < 6) clear = false;
                if (now > v.respawn_at && clear) RespawnVehicle(v);
                continue;
            }
            if (!v.built) continue;
            if (PlayerDrives(v)) Pace(v.paced, v.pace, v.pos, dt), v.wedged = false;
            else v.paced = v.pos, v.pace = {};
            bool empty = Empty(v);
            if (Aircraft(v.type) && (v.seats.empty() || v.seats[0].rider < 0 || v.health <= 0)) Drop(v, dt);  // nobody at the controls
            else if (Aircraft(v.type) && v.seats[0].rider == 0 && !players_[0].bot) {  // the player flies it
                v.rotor = std::min(1.f, v.rotor + dt / 4), Spin(v, dt);
                if (float y; Floor(v.pos.x, v.pos.z, y)) v.ground = y;
            }
            if (v.health <= 0) continue;
            if (v.type != 0xC && !Aircraft(v.type) && !Fixed(v.type) && v.pos.y < nav.water - 1.2f) {  // drowned
                WreckVehicle(v, nullptr);
                continue;
            }
            // left far from home with nobody of its side near: back home after a while
            bool near = false;
            for (const Player& p : players_)
                if (p.Alive() && p.team == v.team && (p.body->pos - v.pos).Flat() < 20) near = true;
            float strayed = Boat(v.type) && !Landings(level_).empty() && !Moored(v) ? 9.f : 30.f;  // a boat off its landing is no use to bots
            bool lost = v.wedged;  // soon, where no bot can drive it out, unless the player would see it go
            for (const Player& p : players_)
                if (!p.bot && p.Alive() && (p.body->pos - v.pos).Flat() < 90) lost = false;
            if (empty && (lost ? (v.pos - v.home).Flat() > 15 : !near && (v.pos - v.home).Flat() > strayed)) {
                if (!v.empty_since) v.empty_since = now;
                if (now - v.empty_since > (lost ? 8 : 60)) {
                    RemoveVehicle(v);
                    v.respawn_at = now + 3;
                    continue;
                }
            } else {
                v.empty_since = 0;
            }
        }
    }

    // An aircraft with nobody flying it, or wrecked, comes down: the blades slow, it drifts on a little and falls. If it
    // hits hard, it breaks.
    void Drop(Vehicle& v, float dt) {
        float was = v.rotor;
        v.rotor = std::max(0.f, v.rotor - dt / 8);
        Spin(v, dt);
        Guest::Hit h = guest.Ray(v.pos + Vec3{0, 0.5f, 0}, v.pos - Vec3{0, 200, 0}, 1 | 2);
        if (h.hit) v.ground = std::max(h.at.y, nav.water);
        float above = h.hit ? v.pos.y - h.at.y - v.rest : 0;
        if (above > (v.flight ? 0.3f : 1.f)) {  // standing, it rests as Place put it: a little off a single ray down
            v.fall += 9.8f * dt;
            float keep = std::max(0.f, 1 - 0.6f * dt);
            v.vel = {v.vel.x * keep, -v.fall, v.vel.z * keep};
            Vec3 next = v.pos + Vec3{v.vel.x, 0, v.vel.z} * dt;
            if (guest.Ray(v.pos, next, 1 | 2).hit) v.vel.x = v.vel.z = 0, next = v.pos;
            next.y = v.pos.y - std::min(above, v.fall * dt);
            v.pos = next, v.flight = 2;
            if (!v.parts.empty()) v.parts[0]->dirty |= 1;
        } else if (v.fall > 0 || v.flight) {
            if (v.health > 0 && (v.fall > 14 || v.pos.y < nav.water - 1.2f)) WreckVehicle(v, nullptr);
            v.fall = 0, v.vel = {}, v.flight = 0;
            Place(v, v.pos);
        } else if (was > 0 && !v.parts.empty()) {
            v.parts[0]->dirty |= 1;  // the blades running down, and once more when they and the engine stop
        }
    }

    void MakeVehicleGhost(Vehicle& vehicle) {
        Vehicle* v = &vehicle;
        {
            v->ghost = Make(kVehicle, 1 | 8, [](BitWriter& w) { w.B(true); }, [v](BitWriter& w, uint32_t m) {
                w.B(m & 1);
                if (m & 1) w.U(uint32_t(std::clamp(int(std::ceil(v->health)), 0, 100)), 7);
                w.B(false), w.B(false);
                w.B(m & 8);
                if (m & 8) w.B(false);  // in the world, not attached to anything
            }, v->templ);
        }
    }

    // Once the client has made a vehicle, its parts: one ComponentGhost for each component that wants one. The
    // vehicle goes into the world when the last arrives.
    void BuildVehicles() {
        for (auto& owned : vehicles_) {
            Vehicle* v = owned.get();
            if (v->built) SeatSims(*v);
            if (v->built || !link.Known(v->ghost)) continue;
            uint32_t net = guest.Net(v->ghost->id);
            if (!net) continue;
            v->built = true;
            VehicleTree& t = trees_[v->templ];
            if (t.units.empty()) ReadTree(net - 0x84, t, v->record);
            if (!t.ok) continue;
            v->obj = net - 0x84;
            ReadSeats(*v);
            if (Aircraft(v->type)) ReadPods(*v);
            for (size_t k = 0; k < t.units.size(); k++) {
                uint8_t index = t.units[k];
                bool root = k == 0;
                v->parts.push_back(Make(kComponent, root ? 1 : 0, [this, v, index](BitWriter& w) {
                    w.U(index, 8), w.U(link.Ref(v->ghost), 10);
                }, [this, v, k](BitWriter& w, uint32_t m) {
                    w.B(false);  // at the packet's time
                    w.B(m & 1);
                    if (m & 1) {
                        if (k == 0) WritePose(w, *v);
                        else WritePart(w, *v, int(k));
                    }
                    w.B(false), w.B(false), w.B(false);
                }));
            }
        }
    }

    // The seats, and where each is in the tree. A soldier in a seat is attached to a ClientSimulation made for it.
    void ReadSeats(Vehicle& v) {
        std::vector<uint32_t> units;
        std::function<void(uint32_t)> visit = [&](uint32_t c) {
            if (!guest.Method(c, 0x74) || R8(c + 0x75) != 0xFF) units.push_back(c);
            for (uint32_t k = 0; k < R8(c + 0x74); k++) visit(R32(R32(c + 0x70) + 4 * k));
        };
        visit(R32(v.obj + 0x100));
        uint32_t list = R32(v.obj + 0xAC);
        int count = int((R32(v.obj + 0xB0) - list) / 4);
        for (int i = 0; i < count; i++) {
            Seat& seat = v.seats.emplace_back();
            seat.entry = R32(list + 4 * i);
            seat.open = R32(seat.entry) == 0x42B9B8;
            for (size_t k = 0; k < units.size() && seat.part < 0; k++) {
                uint32_t u = units[k];
                if (R8(u + 0x75) == 0xFF || R32(R32(u + 0x70) + 4 * R8(u + 0x75)) != seat.entry) continue;
                int n = 0, found = -1;
                std::function<void(uint32_t)> walk = [&](uint32_t c) {
                    if (c == seat.entry) found = n;
                    n++;
                    for (uint32_t j = 0; j < R8(c + 0x74); j++) {
                        uint32_t ch = R32(R32(c + 0x70) + 4 * j);
                        if (R8(ch + 0x75) != 0xFF && R32(R32(ch + 0x70) + 4 * R8(ch + 0x75))) continue;
                        walk(ch);
                    }
                };
                walk(u);
                if (found >= 0) seat.part = int(k), seat.index = uint8_t(found);
            }
            const bool fixed = Fixed(v.type);
            if ((seat.part > 0 || fixed) && seat.part >= 0 && !seat.open) {  // a gunner's part: what it holds, a gun among it
                bool known = true;
                std::function<void(uint32_t)> list = [&](uint32_t c) {
                    seat.walk.push_back(c);
                    switch (R32(c)) {
                    case 0x42C4A0: {
                        GhostType type{};
                        int templ = -1;
                        uint32_t effects = R32(c + 0xE4), desc = effects ? R32(effects + 8) : 0;
                        if (desc && !Projectile(desc, type, templ)) {  // bullets
                            if (!seat.weapon) seat.weapon = c;
                            seat.guns.push_back(c);
                        } else if (desc && fixed && type == kMissile) {
                            seat.weapon = c, seat.missile = templ;
                        }
                        break;
                    }
                    case 0x42C0F8: {  // a joint: its description says about which axis, and how far
                        Seat::Joint j;
                        j.c = c;
                        uint32_t holder = R32(c + 0xDC), desc = holder ? guest.Method(holder, 0x1C) : 0;
                        if (desc) {
                            j.axis = std::abs(int(R32(desc + 0x28)));
                            if (R8(desc + 0x2C))
                                j.lo = std::clamp(RF(desc + 0x30), -180.f, 0.f) * 3.1415927f / 180, j.hi = std::clamp(RF(desc + 0x34), 0.f, 180.f) * 3.1415927f / 180;
                        }
                        seat.joints.push_back(j);
                        break;
                    }
                    case 0x42B628: case 0x42B1A8: case 0x42B9B8: case 0x42C310: case 0x42BB00: break;  // they send nothing
                    case 0x4174F8: known = known && fixed; break;  // the body of a fixed gun: WritePose
                    case 0x42B728: known = known && fixed, seat.seeks = true; break;
                    default: known = false;
                    }
                    for (uint32_t j = 0; j < R8(c + 0x74); j++) {
                        uint32_t ch = R32(R32(c + 0x70) + 4 * j);
                        if (R8(ch + 0x75) != 0xFF && R32(R32(ch + 0x70) + 4 * R8(ch + 0x75))) continue;
                        list(ch);
                    }
                };
                seat.mesh = units[size_t(seat.part)];
                list(seat.mesh);
                seat.gun = known && seat.weapon;
            }
        }
    }

    // A helicopter's rocket pods: the weapons of the pilot's own part (not a gunner's turret) that fire missiles, and
    // where each sits (the translation of the component's matrix).
    void ReadPods(Vehicle& v) {
        v.pods.clear(), v.pod_shots.clear(), v.rocket_templ = -1, v.pod = 0;
        std::function<void(uint32_t)> walk = [&](uint32_t c) {
            GhostType type{};
            int templ = -1;
            uint32_t effects = R32(c) == 0x42C4A0 ? R32(c + 0xE4) : 0, desc = effects ? R32(effects + 8) : 0;
            if (desc && Projectile(desc, type, templ) && type == kMissile) {
                v.pods.push_back({RF(c + 0xB4), RF(c + 0xB8), RF(c + 0xBC)}), v.pod_shots.push_back(0);
                v.rocket_templ = templ;
            }
            for (uint32_t k = 0; k < R8(c + 0x74); k++) {
                uint32_t ch = R32(R32(c + 0x70) + 4 * k);
                uint8_t entry = R8(ch + 0x75);
                if (entry != 0xFF && R32(R32(ch + 0x70) + 4 * entry)) continue;  // a part of its own: a gunner's
                walk(ch);
            }
        };
        walk(R32(v.obj + 0x100));
    }

    // a seat's ClientSimulation, once its part is known to the client
    void SeatSims(Vehicle& v) {
        for (size_t i = 0; i < v.seats.size(); i++) {
            Seat& seat = v.seats[i];
            if (seat.sim || seat.part < 0 || !link.Known(v.parts[size_t(seat.part)])) continue;
            Ghost* part = v.parts[size_t(seat.part)];
            uint8_t index = seat.index;
            seat.sim = Make(kSimulation, 0, [this, part, index](BitWriter& w) { w.U(link.Ref(part), 10), w.B(false), w.U(index, 8); }, nullptr);
        }
    }

    void ReadTree(uint32_t obj, VehicleTree& t, const std::string& name) {
        uint32_t root = R32(obj + 0x100);
        int need = R8(obj + 0x114), n = 0;
        t.seats = int((R32(obj + 0xB0) - R32(obj + 0xAC)) / 4);
        std::function<void(uint32_t, int)> visit = [&](uint32_t c, int depth) {
            int index = n++;
            uint32_t parent = guest.Method(c, 0x74);
            bool unit = !parent || R8(c + 0x75) != 0xFF;
            if (unit) t.units.push_back(uint8_t(index));
            for (uint32_t k = 0; k < R8(c + 0x74); k++) visit(R32(R32(c + 0x70) + 4 * k), depth + 1);
        };
        visit(root, 0);
        bool known = true;
        std::function<void(uint32_t)> walk = [&](uint32_t c) {
            uint32_t vt = R32(c);
            t.walk.push_back(vt), t.tracks.push_back(vt == 0x42AE28 && R32(c + 0x128));
            if (vt == 0x418750) known = false;  // a rigid part: its frame is not known yet
            for (uint32_t k = 0; k < R8(c + 0x74); k++) {
                uint32_t ch = R32(R32(c + 0x70) + 4 * k);
                uint8_t entry = R8(ch + 0x75);
                if (entry != 0xFF && R32(R32(ch + 0x70) + 4 * entry)) continue;  // it has its own ghost
                walk(ch);
            }
        };
        walk(root);
        t.ok = need > 0 && int(t.units.size()) == need && known;
        if (!t.ok) LOGE("bots: vehicle %s can't be sent (%d of %d ghosts, rigid part %d)", name.c_str(), int(t.units.size()), need, !known);
    }

    static void EulerQ(BitWriter& w, float a, float b, float c) {
        const float scale[3] = {3.1415927f, 1.5707964f, 3.1415927f};
        const float v[3] = {a, b, c};
        for (int i = 0; i < 3; i++) {
            int q = std::clamp(int(std::lround(v[i] / scale[i] * 511)), -511, 511);
            w.B(q != 0);
            if (q) w.U(uint32_t(q) & 0x3FF, 10);
        }
    }

    // A world vector as the client reads it (16C27D): a bit for each part that is not zero, after the first of them the
    // index of the width all of them have, and each a signed whole number of steps of 2^-prec.
    static void Sparse(BitWriter& w, const Vec3& v, int prec) {
        static constexpr int kWidth[7] = {1, 3, 5, 7, 9, 11, 13};
        float scale = float(1 << prec);
        int q[3] = {int(std::lround(v.x * scale)), int(std::lround(v.y * scale)), int(std::lround(v.z * scale))};
        int most = std::max({std::abs(q[0]), std::abs(q[1]), std::abs(q[2])});
        if (!most) return w.U(0, 3);
        int i = 1;
        while (i < 7 && most > (1 << (kWidth[i - 1] + prec - 1)) - 1) i++;
        int n = kWidth[i - 1] + prec, hi = (1 << (n - 1)) - 1;
        if (most > hi) return w.Rel(v);  // too big for any width: the plain floats
        bool first = true;
        for (int c : q) {
            w.B(c != 0);
            if (!c) continue;
            if (first) w.U(uint32_t(i), 3), first = false;
            w.U(uint32_t(c) & ((1u << n) - 1), n);
        }
    }
    static constexpr float kRpm = 6.2831853f / 60;  // the client's rotor speeds are in rad/s, its limits in rpm
    // how a vehicle moves, for the client to draw it smoothly between samples
    static Vec3 Velocity(const Vehicle& v) {
        if (Aircraft(v.type)) return v.vel;
        return Vec3{std::sin(v.yaw), 0, std::cos(v.yaw)} * v.speed;
    }

    // the root's motion data: every component in its walk writes its own part, in tree order
    // How a gun fires on the client (its fire logic, 0 if not known yet): held (3, 4) fires on its own clock while the
    // trigger is down, the others fire the rounds counted.
    static uint32_t FireLogic(uint32_t gun) {
        uint32_t remote = gun ? R32(gun + 0xEC) : 0, state = remote ? R32(remote + 8) : 0;
        return state ? R32(state + 4) : 0;
    }
    static bool Held(uint32_t gun) {
        uint32_t logic = FireLogic(gun);
        return !logic || R32(logic + 0x74) == 3 || R32(logic + 0x74) == 4;
    }
    // A gunner's part: its joints' angles and how fast they turn, and its gun's rounds. Nothing else in it sends data.
    void WritePart(BitWriter& w, const Vehicle& v, int part) {
        const Seat* seat = nullptr;
        for (const Seat& s : v.seats)
            if (s.part == part && s.gun) seat = &s;
        if (!seat) return;  // only a bot gunner's part is ever marked
        for (uint32_t c : seat->walk) {
            if (R32(c) == 0x42C0F8) {
                for (const Seat::Joint& j : seat->joints)
                    if (j.c == c) w.B(true), w.Snorm(Turn(j.angle) / 3.1415927f, 16), w.Snorm(std::clamp(j.rate / 75000, -1.f, 1.f), 25);
            } else if (R32(c) == 0x42C4A0) {
                bool gun = std::find(seat->guns.begin(), seat->guns.end(), c) != seat->guns.end() || (seat->missile >= 0 && c == seat->weapon);
                if (gun && seat->missile < 0 && Held(c)) w.B(false), w.U(seat->firing ? 2 : 0, 2), w.B(false), w.B(false);  // held: fires on its own clock
                else if (gun && seat->shots) w.B(true), w.U(uint32_t(seat->shots) & 63, 6), w.B(false), w.B(false);  // counted rounds
                else w.B(false), w.U(0, 2), w.B(false), w.B(false);
            } else if (R32(c) == 0x42B728) {
                w.B(false);
            }
        }
    }
    void WritePose(BitWriter& w, const Vehicle& v) {
        const VehicleTree& t = trees_[v.templ];
        auto wheel = [&w] { w.B(false), w.B(true), w.U(0, 2), w.B(false); };  // no steering, off the ground, still
        int weapon = 0, rotor = 0;
        for (size_t i = 0; i < t.walk.size(); i++) {
            switch (t.walk[i]) {
            case 0x4174F8:  // PhysicsBody: heading, then about the side axis (nose down > 0), then about the long one
                EulerQ(w, Turn(v.yaw), v.roll, Turn(v.pitch));
                w.Pos(v.pos);
                Sparse(w, Velocity(v), 5), w.U(0, 3);  // m/s; not turning
                if (Fixed(v.type) && !v.seats.empty() && v.seats[0].part == 0 && v.seats[0].gun) return WritePart(w, v, 0);  // the rest is its gun's
                break;
            case 0x418250: wheel(); break;
            case 0x42AE28:
                if (t.tracks[i]) wheel();
                break;
            case 0x42B728: w.B(false); break;  // locking
            case 0x42B830:  // engine: running (its sound) and its rpm, 10000 at most
                w.B(v.rotor > 0);
                if (v.rotor > 0) w.Unorm((2000 + 7500 * v.rotor) / 10000, 16);
                break;
            case 0x42BD60: {  // rotor: the blades' angle, their speed; the first (the main one) blows dust up near the ground
                float speed = v.rotor * 450 * kRpm, above = v.pos.y - v.ground;
                bool dust = rotor++ == 0 && speed > 300 * kRpm && above < 15;
                w.Snorm(v.blades / 3.1415927f, 16), w.Snorm(speed / 150000, 25);
                w.B(dust);
                if (dust) {
                    bool water = v.ground <= nav.water;
                    w.Unorm(1 - std::max(0.f, above) / 15, 6), w.B(water);
                    if (!water) w.B(false), w.U(0, 8);  // straight up, the first kind of ground
                }
                break;
            }
            case 0x42C0F8: w.B(false), w.B(false), w.B(true); break;             // wing
            case 0x42C4A0: {  // a weapon: a land vehicle's driver's is the first, a helicopter's pods are all of them; its count of rounds, or idle
                int k = weapon++, shots = Aircraft(v.type) ? (size_t(k) < v.pod_shots.size() ? v.pod_shots[size_t(k)] : 0) : k == 0 ? v.shots : 0;
                if (shots && !v.human) w.B(true), w.U(uint32_t(shots) & 63, 6), w.B(false), w.B(false);
                else w.B(false), w.U(0, 2), w.B(false), w.B(false);
                break;
            }
            }
        }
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
            if (m & 8) w.U(uint32_t(p.captures) & 255, 8), w.U(uint32_t(p.kills) & 255, 8), w.U(uint32_t(p.deaths) & 255, 8);
            w.U(0, 3);
        });
    }

    // ---- life and death

    void Spawn(Player& p, Vec3 at, float yaw) {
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
            if (m & 8) w.Snorm(Turn(AimYaw(*b)) / 6.2831853f, 32), w.Snorm(AimPitch(*b) / 3.1415927f, 32);
            w.U(0, 3);
        }, p.kit);
        possession_->dirty |= 1u << p.slot;
        if (!p.bot) {
            watching_ = true;
            camera_->dirty |= 4, view_->dirty |= 1;
            Menu(kMenuInGame);
        }
    }

    // the aim as the client takes it: in the world, or in an open seat in that seat's frame
    static bool SeatAim(const Body& b) { return b.seat_aim && b.vehicle && b.seat > 0 && b.vehicle->seats[size_t(b.seat)].open; }
    static float AimYaw(const Body& b) { return SeatAim(b) ? b.seat_yaw : b.yaw; }
    static float AimPitch(const Body& b) { return SeatAim(b) ? b.seat_pitch : b.pitch; }
    void WriteMovement(BitWriter& w, const Body& b) {
        w.B(false);  // at the packet's time
        const Ghost* sim = b.vehicle ? b.vehicle->seats[size_t(b.seat)].sim : nullptr;
        if (link.Known(sim)) {  // in a seat, at its place
            w.B(true), w.U(link.Ref(sim), 10);
            w.U(uint32_t(b.weapon), 4);
            w.B(false);
        } else {
            w.B(false);  // in the world
            w.U(uint32_t(b.weapon), 4);
            w.B(true), w.Pos(b.pos);
        }
        w.Rel(b.vel);
        w.U(uint32_t(b.pose), 2), w.U(uint32_t(b.state), 3);
        w.B(false);  // ground material
        w.B(false), w.B(false);
        w.Snorm(Turn(AimYaw(b)) / 6.2831853f, 8), w.Snorm(AimPitch(b) / 3.1415927f, 8);  // see ExactAim
        w.B(true), w.U(uint32_t(b.shots & 63), 6), w.B(b.reload);
        w.B(false);
        w.Unorm(1, 32);
    }

    static float Turn(float a) {  // into -pi..pi; it may come from the client's memory, so any number at all
        return std::isfinite(a) ? std::remainder(a, 6.2831853f) : 0.f;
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
        if (ctf_) Dropped(p, by);
        LeaveSeat(p);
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

    static constexpr double kCrewWait = 8;  // how long a driver waits for someone to man the gun
    static bool GunFree(const Vehicle& v) {
        return std::any_of(v.seats.begin(), v.seats.end(), [](const Seat& s) { return s.gun && s.rider < 0 && s.coming < 0; });
    }
    // The flag of a side nearest a vehicle whose driver is on his way or waiting, with a gun no one mans, if one is near
    // enough to walk to it from there.
    int GunnerWanted(int team, double now) const {
        for (bool air : {true, false})  // the helicopters first
        for (const auto& owned : vehicles_) {
            const Vehicle& v = *owned;
            if (v.team != team || v.gone || v.health <= 0 || v.seats.empty() || v.flight == 2 || Aircraft(v.type) != air) continue;
            bool pilot = v.claimed >= 0 || (v.seats[0].rider >= 0 && players_[size_t(v.seats[0].rider)].bot &&
                                            (air ? v.flight == 1 : now < v.taken_at + kCrewWait - 3));
            bool free = GunFree(v) || (air && std::any_of(v.seats.begin(), v.seats.end(), [](const Seat& s) { return s.open && s.rider < 0 && s.coming < 0; }));
            if (!pilot || !free) continue;
            int best = -1;
            float nearest = air ? 140.f : Boat(v.type) ? 110.f : 35.f;
            for (size_t i = 0; i < flags_.size(); i++)
                if (float d = (flags_[i].pos - Beside(v)).Flat(); flags_[i].Start() && flags_[i].owner == team && d < nearest) nearest = d, best = int(i);
            if (best >= 0) return best;
        }
        return -1;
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
                if (flags_[i].Start() && flags_[i].owner == p.team) mine.push_back(int(i));
            if (mine.empty()) continue;
            if (!ctf_ && mine.size() > 1 && Pick(4))  // mostly not all the way back at the base
                std::erase_if(mine, [this](int i) { return flags_[size_t(i)].base; });
            int flag = p.spawn_flag >= 0 && flags_[size_t(p.spawn_flag)].owner == p.team ? p.spawn_flag
                                                                                         : mine[size_t(Pick(int(mine.size())))];
            int wanted = p.bot ? GunnerWanted(p.team, now) : -1;  // a vehicle of its side waits for a gunner
            if (wanted >= 0) flag = wanted;
            if (p.bot) ChooseKit(p);
            Vec3 at;
            SpawnPlace(flag, at);
            p.wants_spawn = false;
            Vec3 d = centre_ - at;
            Spawn(p, at, std::atan2(-d.x, d.z));
            if (wanted >= 0) p.mind.next_car = now + 3;  // for that gun, not to take a vehicle of its own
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

    // Every weapon's clip and spare rounds; with `put`, sets them instead.
    std::vector<uint32_t> Magazines(uint32_t soldier, const std::vector<uint32_t>* put = nullptr) {
        std::vector<uint32_t> out;
        size_t k = 0;
        for (uint32_t at = soldier ? R32(soldier + 0x158) : 0; at && at < R32(soldier + 0x15C); at += 4)
            for (uint32_t which : {0x14u, 0x18u}) {
                uint32_t sim = R32(R32(at) + which);
                if (!sim || !R32(sim + 8)) continue;
                if (put && k + 1 < put->size()) W32(sim + 0x3C, (*put)[k]), W32(sim + 0x40, (*put)[k + 1]);
                out.push_back(R32(sim + 0x3C)), out.push_back(R32(sim + 0x40)), k += 2;
            }
        return out;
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
        Vehicle* after = nullptr;  // the aircraft a missile follows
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
    Shell& Launch(GhostType type, int templ, int owner, const Vec3& pos, const Vec3& vel, float damage, float radius, double fuse) {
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
        return *shell;
    }
    void Shells(double now, float dt) {
        for (size_t i = 0; i < shells_.size(); i++) {
            Shell& s = *shells_[i];
            if (s.gone) continue;
            if (s.after) Steer(s, now, dt);
            if (!s.rest && !(s.after && s.boom)) {  // a missile close to its aircraft goes off where it is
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
        for (auto& owned : vehicles_) {
            Vehicle& v = *owned;
            if (!v.built || v.health <= 0) continue;
            float far = std::max(0.f, (v.pos - at).Length() - 2.5f);  // from its side, roughly
            if (far < radius) HurtVehicle(v, damage * BlastFactor(v.type) * std::min(1.f, 1.25f * (1 - far / radius)) * 0.6f, &by);
        }
        for (Player& p : players_) {
            if (!p.Alive() || (p.team == by.team && &p != &by) || (p.body->vehicle && !Fixed(p.body->vehicle->type))) continue;
            Vec3 d = p.body->pos + Vec3{0, 0.9f, 0} - at, wall;
            float far = d.Length();
            if (far > radius) continue;
            Vec3 from = at + Vec3{0, 0.4f, 0}, chest = p.body->pos + Vec3{0, 1.2f, 0};
            if (far > 1 && (p.body->vehicle ? guest.Ray(from, chest, 1 | 2).hit : nav.ray(from, chest, wall))) continue;  // his gun is no wall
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
        if (ride_ != kOnFoot) return false;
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
        if (release_) {  // control of whatever the player steers goes back to the server
            release_ = false;
            w.B(true), w.B(true), w.B(false), w.B(false);
            return;
        }
        if (grant_ && now > next_grant_ && players_[0].Alive() && players_[0].body->vehicle) {
            const Body& b = *players_[0].body;
            next_grant_ = now + 0.3;
            // the vehicle's state is not sent: the client keeps its own (sub_00129F7C)
            w.B(true), w.B(true), w.B(false);
            w.B(true), w.U(link.Ref(b.vehicle->ghost), 10), w.U(uint32_t(b.seat), 4), w.U(link.Ref(root_), 10);
            w.U(0, 16);
            return;
        }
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
                        if (p.Alive() && p.team == lead && (p.body->pos - f.pos).Flat() < kFlagRadius) p.score += 20, p.captures++, p.ghost->dirty |= 2 | 8;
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
                tickets_[t] = 0;
                EndRound(t ^ 1);
            }
    }

    void EndRound(int winner) {  // -1: a draw
        winner_ = winner, round_over_ = Now() + 15;
        LOGI("bots: round over, team %d wins", winner_);
        Menu(kMenuRoundEnd);
    }

    // To another map: the client is sent back to its clock sync, which leaves its level, then loaded as on joining
    // (Control). Its objects go first, so the next level's start from nothing.
    void ChangeLevel(int next) {
        LOGI("bots: next map %s", kLevels[next].name);
        level_ = next, ctf_ = game::g_bots_mode == 1;
        running_ = false, changing_ = true, searching_ = -1, sea_for_ = -1;
        ride_ = kOnFoot, grant_ = false, release_ = false;
        link.DestroyAll();
        players_.clear(), flags_.clear(), corpses_.clear(), shells_.clear(), strikes_.clear(), vehicles_.clear(), trees_.clear();
        root_ = possession_ = menu_ = camera_ = overview_ = view_ = clock_ = carrying_ = nullptr, teams_[0] = teams_[1] = nullptr;
    }

    void NextRound() {
        LOGI("bots: next round");
        round_over_ = 0;
        for (int t = 0; t < 2; t++) tickets_[t] = Tickets(), teams_[t]->dirty |= 1;
        captures_[0] = captures_[1] = 0;
        if (ctf_) NewCtfRound();
        else
            for (Flag& f : flags_) f.owner = f.home, f.attacker = -1, f.raised = f.owner >= 0, f.ghost->dirty |= 1, f.marker->dirty |= 1;
        for (Player& p : players_) {
            if (p.Alive()) {
                LeaveSeat(p);
                p.body->alive = false;
                corpses_.push_back({p.body, 0});
                possession_->dirty |= 1u << p.slot;
            }
            p.score = p.kills = p.deaths = p.captures = 0, p.ghost->dirty |= 2 | 8;
            p.respawn = Now() + 2, p.spawn_flag = -1;
        }
        players_[0].wants_spawn = false;
        watching_ = false, view_->dirty |= 1;
        for (auto& owned : vehicles_) {  // the helicopters back on the ground at home, still
            Vehicle& v = *owned;
            if (!Aircraft(v.type) || v.gone || !v.built || v.health <= 0) continue;
            v.flight = 0, v.vel = {}, v.fall = 0, v.rotor = 0, v.prey = -1, v.run_until = 0;
            v.yaw = v.home_yaw;
            Place(v, v.home);
        }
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
        uint32_t list = soldier ? R32(soldier + 8 + 0xAC) : 0, seat = list ? R32(list) : 0, what = soldier + 8, number = 0;
        const Body* b = players_.empty() || !players_[0].Alive() ? nullptr : players_[0].body.get();
        if (ride_ == kDriving && b && b->vehicle && !b->vehicle->seats[size_t(b->seat)].open)
            seat = b->vehicle->seats[size_t(b->seat)].entry, what = b->vehicle->obj, number = uint32_t(b->seat);
        if (!manager || R32(manager + 0xC8) == seat) return;
        LOGE("bots: the controller goes to %X from %X", seat, R32(manager + 0xC8));
        X86Context& ctx = *guest.ctx;
        uint32_t esp = ctx.esp, at = (esp - 32) & ~3u;
        W32(at, number), W32(at + 4, seat ? what : 0);  // the seat's number and what it is in
        ctx.esp = at - 16;
        CallGuest(ctx, 0x12CBC4, {at, 0});
        ctx.esp = esp;
    }

    void Play(double now, float dt) {
        Controls();
        BuildVehicles();
        if (round_over_) {
            if (now > round_over_) {
                int next = NextLevel(level_);
                if (next != level_ || (game::g_bots_mode == 1) != ctf_) ChangeLevel(next);
                else NextRound();
            }
            return;
        }
        Respawns(now);
        Player& me = players_[0];
        if (me.Alive()) ReadLocal(me);
        Ride(me, now);
        Riders();
        Vehicles(now, dt);
        for (Player& p : players_)
            if (p.bot && p.Alive()) Think(p, now, dt);
        Shells(now, dt);
        if (ctf_) Banners(now);
        else Flags(dt);
        SeatPasses();
        static double next = 0;
        if (now > next) next = now + 5, Report();
    }

    void SeatPasses() {
        seat_pass_.clear();
        for (Player& p : players_) {
            Vehicle* v = p.Alive() ? p.body->vehicle : nullptr;
            if (!v || !v->obj || !p.body->seated || p.body->seat < 0 || !v->seats[size_t(p.body->seat)].open) continue;
            uint32_t s = SoldierOf(p);
            if (!s) continue;
            seat_pass_.push_back({s + 0xC, v->obj + 4});
            for (Player& q : players_)
                if (&q != &p && q.Alive() && q.body->vehicle == v && q.body->seated)
                    if (uint32_t o = SoldierOf(q)) seat_pass_.push_back({s + 0xC, o + 0xC});
        }
    }
    std::vector<std::pair<uint32_t, uint32_t>> seat_pass_;  // (a seated shooter's soldier+0xC, what his rounds pass through)

    void Report() {
        int alive = 0, moving = 0;
        for (Player& p : players_) alive += p.Alive(), moving += p.Alive() && p.body->vel.Flat() > 0.5f;
        std::string flags;
        for (Flag& f : flags_)
            if (f.kind == Flag::kHold) flags += f.owner < 0 ? '-' : char('0' + f.owner);
            else if (f.kind == Flag::kBanner) flags += f.carrier >= 0 ? 'c' : f.away ? 'd' : 'h';
        if (ctf_) flags += " captures " + std::to_string(captures_[0]) + " " + std::to_string(captures_[1]);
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

    static bool Driving(const Player& p) { return p.body->vehicle && p.body->seat == 0 && !Boat(p.body->vehicle->type); }

    // The way over the water for a boat's driver: quick to find, so it does not wait for the soldiers' searches.
    void SeaPaths() {
        auto asks = [](const Player& p) { return p.bot && p.Alive() && p.mind.wants_path && p.body->vehicle && p.body->seat == 0 && Boat(p.body->vehicle->type); };
        if (sea_for_ >= 0 && (!asks(players_[size_t(sea_for_)]) || (players_[size_t(sea_for_)].mind.goal - sea_goal_).Length() > 1)) sea_for_ = -1;
        for (Player& p : players_)
            if (sea_for_ < 0 && asks(p)) {
                sea_for_ = p.slot, sea_goal_ = p.mind.goal;
                const Vehicle* own = p.body->vehicle;
                Vec3 goal = p.mind.goal;
                sea.taken = [this, own, goal](const Vec3& at) {
                    if ((at - own->pos).Flat() < 12 || (at - goal).Flat() < 8) return false;
                    return std::any_of(vehicles_.begin(), vehicles_.end(), [&](const auto& o) {
                        return o.get() != own && Boat(o->type) && !o->gone && std::fabs(o->speed) < 1 && (o->pos - at).Flat() < 11;
                    });
                };
                sea.water = nav.water, sea.afloat = true, sea.wide = 2.8f;
                sea.Begin(p.body->vehicle->pos, p.mind.goal);
            }
        if (sea_for_ < 0 || !sea.Run(0.003)) return;
        Player& p = players_[size_t(sea_for_)];
        Vehicle& v = *p.body->vehicle;
        sea_for_ = -1;
        p.mind.wants_path = false, p.mind.path = sea.path, p.mind.at = 1;
        if (!sea.reached && v.landing >= 0 && (sea.path.back() - p.mind.goal).Flat() > 15) v.cut_off |= 1u << v.landing, v.landing = -1;
    }

    void Paths() {
        SeaPaths();
        if (searching_ < 0) {
            for (Player& p : players_)  // a driver waiting first: it is stopped until it has a way
                if (searching_ < 0 && p.bot && p.Alive() && p.mind.wants_path && Driving(p)) {
                    searching_ = p.slot, searched_ = p.body, search_began_ = Now();
                    nav.wide = 1.7f;
                    Vec3 from = p.body->vehicle->pos;  // from the ground under it
                    Guest::Hit h = guest.Ray(from + Vec3{0, 0.3f, 0}, from - Vec3{0, 6, 0}, 1 | 2);
                    if (h.hit) from.y = h.at.y;
                    search_goal_ = p.mind.goal;
                    nav.Begin(from, p.mind.goal);
                }
            for (size_t i = 0; i < players_.size() && searching_ < 0; i++) {
                Player& p = players_[next_search_ = (next_search_ + 1) % players_.size()];
                if (p.bot && p.Alive() && p.mind.wants_path && !(p.body->vehicle && Boat(p.body->vehicle->type))) {
                    searching_ = p.slot, searched_ = p.body, search_began_ = Now();
                    nav.wide = p.body->vehicle && p.body->seat == 0 ? 1.7f : 0;
                    search_goal_ = p.mind.goal;
                    nav.Begin(p.body->pos, p.mind.goal);
                }
            }
            if (searching_ < 0) return;
        }
        if (!nav.Run(nav.wide > 0 ? 0.006 : 0.0025)) return;
        Player& p = players_[size_t(searching_)];
        searching_ = -1;
        if (p.body != searched_ || !p.Alive()) return;
        bool driving = p.body->vehicle && p.body->seat == 0;
        if ((p.mind.goal - search_goal_).Length() > 1 || driving != (nav.wide > 0)) return;  // asked again meanwhile
        p.mind.wants_path = false;
        p.mind.path = nav.path, p.mind.at = 1;
        static int n = 0;
        if (n++ < 150)
            LOGI("bots: path of %s to %s: %u steps, %s", p.name.c_str(),
                 p.mind.flag >= 0 ? flags_[size_t(p.mind.flag)].name.c_str() : "-", unsigned(nav.path.size()),
                 nav.reached ? "reached" : "not reached");
        if (!nav.reached) p.mind.flag_until = Now() + 20;
        if (Vehicle* v = driving ? p.body->vehicle : nullptr; v && !nav.reached && nav.path.size() < 4 && Now() >= v->reverse_until)
            v->shunned_until = Now() + ((v->pos - v->taken_from).Flat() < 20 ? 300 : 120), p.mind.car_stuck = 9;  // wedged, or as near as it gets
        else if (!nav.reached && !driving && p.mind.car && p.mind.car_seat == 0 && !Fixed(p.mind.car->type) &&
                 (nav.path.back() - Beside(*p.mind.car)).Flat() > Within(*p.mind.car))
            p.mind.car->shunned_until = Now() + 120, p.mind.car_until = 0;  // out of reach: something else, then
        if (driving && (p.body->vehicle->wedged = !nav.reached && nav.boxed))
            p.body->vehicle->shunned_until = std::max(p.body->vehicle->shunned_until, Now() + 60);
        bool nowhere = nav.path.size() < 2 || (nav.boxed && (nav.path.back() - p.body->pos).Flat() < 1);
        if (nav.reached) p.mind.boxed = 0;
        else if (nowhere && !p.body->vehicle && !Restart(p)) Scramble(p);
    }

    // Boxed in for good: begun again from one of its side's places, unless the player is near enough to see it happen.
    bool Restart(Player& p) {
        if (++p.mind.boxed < 6) return false;
        for (const Player& o : players_)
            if (!o.bot && o.Alive() && (o.body->pos - p.body->pos).Flat() < 90) return false;
        std::vector<int> mine;
        for (size_t i = 0; i < flags_.size(); i++)
            if (flags_[i].Start() && flags_[i].owner == p.team) mine.push_back(int(i));
        if (mine.empty()) return false;
        if (Carries(p)) Dropped(p, nullptr);
        SpawnPlace(mine[size_t(Pick(int(mine.size())))], p.body->pos);
        p.body->vel = {}, p.body->ghost->dirty |= 4;
        p.mind.boxed = 0;
        ChooseFlag(p, Now());
        return true;
    }
    // Boxed in: where a vehicle was left on a slope too steep to walk, or in the shallows, no search gets anywhere. A
    // few steps down the slope, or up out of the water, and it looks again.
    void Scramble(Player& p) {
        Body& b = *p.body;
        bool wet = b.pos.y < nav.water - 0.3f;
        float best = 1e9f;
        Vec3 to;
        for (int i = 0; i < 12; i++) {
            float a = float(i) * 0.5235988f + Random(0, 0.5f), far = Random(2, 4);
            Vec3 at = b.pos + Vec3{std::sin(a), 0, std::cos(a)} * far;
            Guest::Hit h = guest.Ray(at + Vec3{0, 3, 0}, at - Vec3{0, 9, 0}, 1 | 2);
            if (!h.hit || h.at.y < std::min(b.pos.y, nav.water - 0.6f)) continue;
            Vec3 wall;
            if (nav.ray(b.pos + Vec3{0, 0.9f, 0}, h.at + Vec3{0, 1.2f, 0}, wall)) continue;
            if (float score = (wet ? -h.at.y : h.at.y) + Random(0, 0.8f); score < best) best = score, to = h.at;
        }
        if (best > 1e8f) return;
        p.mind.path = {b.pos, to}, p.mind.at = 1;
        p.mind.flag_until = Now() + 1;
    }

    void ChooseFlag(Player& p, double now) {
        if (ctf_) return ChooseCtf(p, now);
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
            if (choice < 0 || d < best) best = d, choice = int(i);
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
        Vec3 from = p.body->vehicle ? p.body->vehicle->pos + Vec3{0, 2.6f, 0} : Eye(*p.body);
        Vec3 to = o.body->pos + Vec3{0, 1.1f, 0}, d = to - from;
        float length = d.Length(), skip = p.body->vehicle ? 5.f : 0.7f;
        if (length < skip + 0.5f) return true;
        Guest::Hit h = guest.Ray(from + d * (skip / length), to);
        uint32_t s = SoldierOf(o);
        if (!h.hit || (s && h.entity - s < 0x300)) return true;
        return o.body->vehicle && o.body->vehicle->obj && h.entity == o.body->vehicle->obj + 4;
    }

    void Look(Player& p, double now) {
        Mind& m = p.mind;
        Body& b = *p.body;
        m.next_look = now + Random(0.15f, 0.3f);
        const Gun& gun = GunOf(p);
        const VehicleGun* big = GunInHand(p);
        float range = big ? big->range : gun.range;
        float best = 1e9f;
        int found = -1;
        for (Player& o : players_) {
            if (!o.Alive() || o.team == p.team) continue;
            Vec3 d = o.body->pos - b.pos;
            float flat = d.Flat();
            if (flat > range || (o.body->vehicle && Aircraft(o.body->vehicle->type) && flat > 90)) continue;  // a rifle is no use at a helicopter far off
            float off = std::fabs(Turn(std::atan2(-d.x, d.z) - b.yaw));
            if (off > 1.1f && flat > 12 && now - m.alarmed > 2 && !big) continue;
            float value = flat * (o.slot == m.target ? 0.6f : 1.f) * (Carries(o) ? 0.5f : 1.f);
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
        if (ctf_ && m.target >= 0) {  // where all is running, someone running past is not so easily hit
            const Body* b = players_[size_t(m.target)].body.get();
            if (b && !b->vehicle) m.error_yaw += std::normal_distribution<float>(0, 0.008f * std::min(7.f, b->vel.Flat()))(random_);
        }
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
        if (b.vehicle) {
            Drive(p, now, dt);
            return;
        }
        if (!b.outside) return;  // getting out
        if (m.flag < 0 || (now > m.flag_until && !(ctf_ && m.car))) ChooseFlag(p, now);
        WantVehicle(p, now);
        WantGun(p, now);
        if (m.car && !Reach(p, now)) return;
        if (ctf_ && m.flag >= 0 && !m.wants_path && m.at >= m.path.size() && (Carries(p) || flags_[size_t(m.flag)].kind == Flag::kBanner)) {
            Vec3 at = flags_[size_t(m.flag)].pos;  // a path ends near its goal, a flag has to be touched
            if (float d = (at - b.pos).Flat(); d > 1 && d < 9 && nav.Line(b.pos, at)) m.path = {b.pos, at}, m.at = 1;
        }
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
        bool runs = ctf_ && (Carries(p) || (m.flag >= 0 && flags_[size_t(m.flag)].kind == Flag::kBanner));  // for a flag, or with one
        float pace = fighting ? runs ? 4.8f : 2.8f : 6.2f;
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
        bool still = fighting && !runs && now - m.seen_since < 8 && far > 25 && (gun.burst == 1 || gun.burst >= 10);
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

    static constexpr float kTickets = 100, kCtfTickets = 200, kFlagRadius = 16, kPitchUp = 1;
    bool running_ = false, watching_ = false;
    int level_ = 0, menu_state_ = kMenuInGame, winner_ = 0;
    bool changing_ = false;  // the client leaves its level: waiting for its objects to go before it loads the next
    std::string sides_[2];
    float Tickets() const { return ctf_ ? kCtfTickets : kTickets; }  // what a side starts with
    float tickets_[2] = {kTickets, kTickets};
    uint32_t bullet_ = 0;
    Vec3 bullet_at_;
    double next_correction_ = 0, last_tick_ = 0, round_over_ = 0;
    Ghost *root_ = nullptr, *teams_[2] = {}, *possession_ = nullptr, *menu_ = nullptr, *camera_ = nullptr, *overview_ = nullptr,
          *view_ = nullptr;
    std::vector<Player> players_;
    std::vector<Flag> flags_;
    std::vector<Kit> kits_;
    std::map<std::string, int> vehicle_templ_;  // record name -> the client's template index
    std::map<int, int> vehicle_type_;           // template index -> VehicleType
    std::map<int, VehicleTree> trees_;
    std::vector<std::unique_ptr<Vehicle>> vehicles_;
    enum RideState { kOnFoot, kGetIn, kGrant, kDriving, kGetOut } ride_ = kOnFoot;
    bool release_ = false, grant_ = false;
    double next_grant_ = 0;
    uint32_t last_buttons_ = 0;
    std::vector<Corpse> corpses_;
    double search_began_ = 0;
    uint32_t last_shell_ = 0;
    double last_shell_at_ = 0;
    Vec3 search_goal_, sea_goal_;
    int sea_for_ = -1;  // the boat driver whose way is being looked for
    std::vector<std::shared_ptr<Shell>> shells_;
    std::vector<Strike> strikes_;
    int searching_ = -1;
    size_t next_search_ = 0;
    std::shared_ptr<Body> searched_;
    std::mt19937 random_{std::random_device{}()};
    bool ctf_ = false;  // Capture the Flag, else Conquest
    int captures_[2] = {};
    double round_ends_ = 0, clock_at_ = 0;
    std::string line_;  // the clock's, as last sent
    Vec3 centre_;  // of the ground fought over
    Ghost *clock_ = nullptr, *carrying_ = nullptr;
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

// A vehicle's state in a correction that gives the player its controls. The server has no copy of it: the client
// keeps what it has (Match::WriteMoves sends none).
X86_EXTERN_FUNC(__imp__sub_00129F7C);
X86_FUNC(sub_00129F7C) {
    if (!joined) return __imp__sub_00129F7C(ctx, base);
    Return(ctx, 0, 4);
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
X86_EXTERN_FUNC(__imp__sub_001D8631);
X86_FUNC(sub_001D8631) {  // the shot a missile's description gives the client to fire: it does nothing (ret 20h)
    if (match) match->ClientRocket(R32(ctx.esp + 8), R32(ctx.esp + 0x10));
    __imp__sub_001D8631(ctx, base);
}

X86_EXTERN_FUNC(__imp__sub_001D9F10);
X86_FUNC(sub_001D9F10) {
    if (match) match->Bullet(ctx.ecx, R32(ctx.esp + 16));
    __imp__sub_001D9F10(ctx, base);
    if (match) match->Bullet(0, 0);
}
X86_EXTERN_FUNC(__imp__sub_001DA408);
X86_FUNC(sub_001DA408) {  // a bullet's ray filter: ecx = bullet+0x24, [esp+4] = entity; al = entity != bullet+0x34; ret 4
    uint32_t self = R32(ctx.ecx + 0x10), entity = R32(ctx.esp + 4);
    __imp__sub_001DA408(ctx, base);
    if (match && self && (ctx.eax & 0xFF) && match->SeatPass(self, entity)) ctx.eax &= ~0xFFu;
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
