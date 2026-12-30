#include "bots_nav.h"

#include <algorithm>
#include <chrono>
#include <cmath>

namespace bots {
namespace {
constexpr int kDir[8][2] = {{1, 0}, {1, 1}, {0, 1}, {-1, 1}, {-1, 0}, {-1, -1}, {0, -1}, {1, -1}};
constexpr float kRadius = 0.35f;
constexpr size_t kMaxNodes = 40000;
}  // namespace

uint32_t Nav::Key(const Vec3& p) {
    int x = int(std::floor(p.x / kCell)), z = int(std::floor(p.z / kCell)), level = int(std::floor((p.y + 64) / 2.5f));
    return uint32_t(x & 1023) | uint32_t(z & 1023) << 10 | uint32_t(level & 255) << 20 | 1u << 31;
}

uint32_t Nav::FineKey(const Vec3& p) {
    int x = int(std::floor(p.x / kFine)), z = int(std::floor(p.z / kFine)), level = int(std::floor((p.y + 64) / 2.5f));
    return uint32_t(x & 1023) | uint32_t(z & 1023) << 10 | uint32_t(level & 255) << 20 | 3u << 30;
}

bool Nav::Ground(Vec3& p, float up, float down) {
    Vec3 at;
    rays++;
    if (!ray({p.x, p.y + up, p.z}, {p.x, p.y - down, p.z}, at)) return false;
    p.y = at.y;
    return true;
}

bool Nav::Step(const Vec3& from, Vec3& to) {
    Vec3 b{to.x, from.y, to.z};
    float d = (b - from).Flat();
    if (d < 0.01f) return true;
    if (!Ground(b, std::min(1.6f, 0.4f + d), 1.5f + d) || b.y < water - 0.6f) return false;
    if (std::fabs(b.y - from.y) > 0.45f + d * 1.1f) return false;
    // no ledge, crate or hole between the two
    Vec3 mid = (from + b) * 0.5f;
    float line = mid.y;
    if (d > 0.6f && (!Ground(mid, 1.2f, 1.5f) || std::fabs(mid.y - line) > 0.5f)) return false;
    Vec3 side = Vec3{-(b.z - from.z), 0, b.x - from.x} * (kRadius / d), at;
    for (const Vec3& offset : {side + Vec3{0, 0.6f, 0}, side * -1 + Vec3{0, 0.6f, 0}, Vec3{0, 1.6f, 0}}) {
        rays++;
        if (ray(from + offset, b + offset, at)) return false;
    }
    to = b;
    return true;
}

bool Nav::Line(const Vec3& from, const Vec3& to) {
    Vec3 d = to - from, at = from;
    int steps = std::max(1, int(std::ceil(d.Flat() / kCell)));
    for (int i = 1; i <= steps; i++) {
        Vec3 next = from + d * (float(i) / float(steps));
        if (!Step(at, next)) return false;
        at = next;
    }
    return std::fabs(at.y - to.y) < 1.5f;
}

// One straight stretch of water a boat fits through: deep enough at its end, nothing in the way at the hull or above it.
bool Nav::Sail(const Vec3& from, const Vec3& to) {
    Vec3 at, d = to - from;
    rays++;
    if (!solid({to.x, water + 2.4f, to.z}, {to.x, water - 150, to.z}, at) || at.y > water - 1.1f) return false;  // no bottom: off the map
    Vec3 side = Vec3{-d.z, 0, d.x} * (searching_wide_ / std::max(0.01f, d.Flat()));
    for (float s : {0.f, 1.f, -1.f})
        for (float h : {-0.8f, 0.5f, 1.8f}) {
            rays++;
            if (solid(from + side * s + Vec3{0, h, 0}, to + side * s + Vec3{0, h, 0}, at)) return false;
        }
    return true;
}

void Nav::Sea(uint32_t key, const Vec3& pos, float g) {
    int cx = int(std::floor(pos.x / kSea)), cz = int(std::floor(pos.z / kSea));
    for (const auto& dir : kDir) {
        int x = cx + dir[0], z = cz + dir[1];
        if (x < 0 || z < 0) continue;
        Vec3 to{(float(x) + 0.5f) * kSea, water, (float(z) + 0.5f) * kSea};
        uint32_t k = SeaKey(x, z);
        float cost = g + (to - pos).Length();
        if (auto it = nodes_.find(k); it != nodes_.end() && (it->second.closed || it->second.g <= cost)) continue;
        if (taken(to) || !Sail(pos, to)) continue;
        nodes_[k] = {to, cost, key, false};
        open_.push_back({cost + Guess(to), k});
        std::push_heap(open_.begin(), open_.end());
    }
}

void Nav::Begin(const Vec3& from, const Vec3& to) {
    path.clear();
    goal_ = to;
    reached = boxed = false;
    sea_ = afloat;
    fine_ = false;
    searching_wide_ = wide, start_ = from;
    if (sea_) goal_.y = start_.y = water;
    Seed();
    most_ = std::min(kMaxNodes, 4000 + size_t(best_distance_) * 250);  // near things out of reach are given up soon
    busy_ = true;
}

void Nav::Seed() {
    nodes_.clear(), open_.clear();
    uint32_t key = sea_ ? SeaKey(int(std::floor(start_.x / kSea)), int(std::floor(start_.z / kSea))) : Key(start_);
    nodes_[key] = {start_, 0, 0, false};
    open_.push_back({Guess(start_), key});
    best_ = key, best_distance_ = (start_ - goal_).Flat();
}

void Nav::Finish(uint32_t key) {
    busy_ = false;
    for (uint32_t k = key; k; k = nodes_[k].parent) path.push_back(nodes_[k].pos);
    std::reverse(path.begin(), path.end());
}

bool Nav::Run(double seconds) {
    using clock = std::chrono::steady_clock;
    auto end = clock::now() + std::chrono::duration_cast<clock::duration>(std::chrono::duration<double>(seconds));
    while (busy_) {
        if (open_.empty() && !fine_ && !sea_ && searching_wide_ <= 0 && nodes_.size() < 600) {  // boxed in
            fine_ = true;
            Seed();
            continue;
        }
        if (open_.empty() || nodes_.size() > most_) {
            boxed = nodes_.size() < (fine_ ? 150 : 40);
            Finish(best_);
            break;
        }
        std::pop_heap(open_.begin(), open_.end());
        uint32_t key = open_.back().key;
        open_.pop_back();
        Node& n = nodes_[key];
        if (n.closed) continue;
        n.closed = true;
        Vec3 pos = n.pos;
        float g = n.g, left = (pos - goal_).Flat();
        if (left + std::fabs(pos.y - goal_.y) < best_distance_) best_ = key, best_distance_ = left + std::fabs(pos.y - goal_.y);
        if (left < (sea_ ? kSea : kCell) * 1.5f && std::fabs(pos.y - goal_.y) < 2.5f) {
            reached = true;
            Finish(key);
            break;
        }
        if (sea_) {
            Sea(key, pos, g);
            if (clock::now() > end) return !busy_;
            continue;
        }
        // A cell's steps start from its centre, or from the place in it the search came in at when that has no ground.
        Cell& cell = cells_[Key(pos)];
        int cx = int(std::floor(pos.x / kCell)), cz = int(std::floor(pos.z / kCell)), ways = 0;
        auto add = [&](const Vec3& to, uint32_t k) {
            ways++;
            float cost = g + (to - pos).Length() + std::max(0.f, to.y - pos.y);
            auto [it, fresh] = nodes_.try_emplace(k);
            if (!fresh && (it->second.closed || it->second.g <= cost)) return;
            it->second = {to, cost, key, false};
            open_.push_back({cost + Guess(to), k});
            std::push_heap(open_.begin(), open_.end());
        };
        for (int i = 0; i < 8; i++) {
            Vec3 to{(float(cx + kDir[i][0]) + 0.5f) * kCell, pos.y, (float(cz + kDir[i][1]) + 0.5f) * kCell};
            bool centred = std::fabs(pos.x - (float(cx) + 0.5f) * kCell) < 0.01f && std::fabs(pos.z - (float(cz) + 0.5f) * kCell) < 0.01f;
            if (centred && cell.known >> i & 1) {
                if (!(cell.open >> i & 1)) continue;
                to.y = cell.y[i];
            } else {
                bool ok = Step(pos, to);
                if (centred) {
                    cell.known |= uint8_t(1 << i);
                    if (ok) cell.open |= uint8_t(1 << i), cell.y[i] = to.y;
                }
                if (!ok) continue;
            }
            if (searching_wide_ > 0) {  // not kept with the cell: that is a soldier's
                Vec3 d = to - pos, at;
                if (std::fabs(d.y) > 0.8f * d.Flat()) continue;  // a hillside is no road
                // nor is the side of one, unless it stands there already: across the way the ground slopes no more than along it
                if ((pos - start_).Flat() > 6) {
                    Vec3 across = Vec3{-d.z, 0, d.x} * (0.6f / std::max(0.01f, d.Flat())), l = to + across, r = to - across;
                    if (Ground(l, 1.2f, 1.5f) && Ground(r, 1.2f, 1.5f)) {
                        float a = l.y - to.y, b = to.y - r.y;
                        if (a * b > 0 && std::min(std::fabs(a), std::fabs(b)) > 0.8f * 0.6f) continue;
                    }
                }
                Vec3 side = Vec3{-d.z, 0, d.x} * (searching_wide_ / std::max(0.01f, d.Flat())), up{0, 1.1f, 0}, high{0, 2.1f, 0};
                rays += 4;
                if (ray(pos + side + up, to + side + up, at) || ray(pos - side + up, to - side + up, at)) continue;
                if (ray(pos + side + high, to + side + high, at) || ray(pos - side + high, to - side + high, at)) continue;  // a vehicle is tall
            }
            add(to, Key(to));
        }
        // Out of a trench or a passage too narrow and winding for the cells: half the step finds its way along. Only there,
        // or it would take a beam over a river for a bridge.
        if (fine_ && ways <= 2 && (pos - start_).Flat() < 80) {
            int fx = int(std::floor(pos.x / kFine)), fz = int(std::floor(pos.z / kFine));
            for (const auto& dir : kDir) {
                Vec3 to{(float(fx + dir[0]) + 0.5f) * kFine, pos.y, (float(fz + dir[1]) + 0.5f) * kFine};
                if (Step(pos, to)) add(to, FineKey(to));
            }
        }
        if (clock::now() > end) return !busy_;
    }
    return true;
}

}  // namespace bots
