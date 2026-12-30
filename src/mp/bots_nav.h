// Where a bot can walk. The level has no navigation data for this, so the ground is felt out with the game's own ray
// casts, cell by cell, as paths need it; what was found is kept for the next path.
#pragma once
#include <cstdint>
#include <functional>
#include <unordered_map>
#include <vector>

#include "bots_net.h"

namespace bots {

class Nav {
public:
    // first thing hit between two points, soldiers left out
    std::function<bool(const Vec3& from, const Vec3& to, Vec3& at)> ray;
    float water = -1000;
    float wide = 0;  // a vehicle's half width, for the search begun next: steps need that much room on either side

    std::function<bool(const Vec3& from, const Vec3& to, Vec3& at)> solid;  // the same, only the land and what is built on it
    std::function<bool(const Vec3& at)> taken;  // where another boat lies
    bool afloat = false;  // the search begun next is a boat's: over deep, open water, `wide` to either side of its middle

    static constexpr float kCell = 2.5f, kFine = 1.25f, kSea = 5;

    void Clear() { cells_.clear(), open_.clear(), nodes_.clear(), busy_ = false; }

    // one straight step of up to a cell's diagonal; `to.y` becomes the ground there
    bool Step(const Vec3& from, Vec3& to);
    // the same over any distance
    bool Line(const Vec3& from, const Vec3& to);

    // A search runs a slice at a time. Begin, then Run until it is not Busy; the path ends at the cell closest to the goal.
    void Begin(const Vec3& from, const Vec3& to);
    bool Busy() const { return busy_; }
    bool Run(double seconds);  // true when finished
    std::vector<Vec3> path;
    bool reached = false;
    bool boxed = false;    // nor could it get more than a few steps from where it began

    uint32_t rays = 0;
    uint32_t cells() const { return uint32_t(cells_.size()); }

private:
    struct Cell {
        uint8_t known = 0, open = 0;
        float y[8] = {};
    };
    struct Node {
        Vec3 pos;
        float g = 0;
        uint32_t parent = 0;
        bool closed = false;
    };
    struct Open {
        float f;
        uint32_t key;
        bool operator<(const Open& o) const { return f > o.f; }
    };
    static uint32_t Key(const Vec3& p);
    static uint32_t FineKey(const Vec3& p);
    static uint32_t SeaKey(int x, int z) { return uint32_t(x & 1023) | uint32_t(z & 1023) << 10 | 1u << 31; }
    bool Sail(const Vec3& from, const Vec3& to);
    void Sea(uint32_t key, const Vec3& pos, float g);
    float Guess(const Vec3& p) const { return (p - goal_).Flat() * 1.15f; }
    bool Ground(Vec3& p, float up, float down);
    void Finish(uint32_t key);
    void Seed();

    std::unordered_map<uint32_t, Cell> cells_;
    std::unordered_map<uint32_t, Node> nodes_;
    std::vector<Open> open_;
    Vec3 goal_;
    uint32_t best_ = 0;
    float best_distance_ = 0;
    bool busy_ = false;
    float searching_wide_ = 0;
    size_t most_ = 0;
    bool fine_ = false;  // begun again with half steps: whole ones got nowhere
    bool sea_ = false;
    Vec3 start_;
};

}  // namespace bots
