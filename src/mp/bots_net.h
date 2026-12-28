// The wire side of the local match server (bots.cpp): the game's bit streams, its UDP transport and the replication of
// "ghost" objects, as the multiplayer client reads them. Only the client is on the disc, so this is the other end.
#pragma once
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace bots {

struct Vec3 {
    float x = 0, y = 0, z = 0;
    Vec3 operator+(const Vec3& o) const { return {x + o.x, y + o.y, z + o.z}; }
    Vec3 operator-(const Vec3& o) const { return {x - o.x, y - o.y, z - o.z}; }
    Vec3 operator*(float s) const { return {x * s, y * s, z * s}; }
    float Length() const { return std::sqrt(x * x + y * y + z * z); }
    float Flat() const { return std::sqrt(x * x + z * z); }
};

// most significant bit first
class BitWriter {
public:
    uint32_t size() const { return bits_; }
    const std::vector<uint8_t>& bytes() const { return data_; }
    void U(uint32_t v, int n) {
        for (int i = n - 1; i >= 0; i--) Put(i < 32 && (v >> i & 1));
    }
    void B(bool v) { Put(v); }
    void F32(float v) { U(std::bit_cast<uint32_t>(v), 32); }
    void F31(float v) { U(std::bit_cast<uint32_t>(v < 0 ? 0.f : v) & 0x7FFFFFFF, 31); }
    void Raw(const void* p, size_t n) {
        for (size_t i = 0; i < n; i++) U(static_cast<const uint8_t*>(p)[i], 8);
    }
    void Str(const std::string& s) {
        U(uint32_t(s.size()), 10);
        Raw(s.data(), s.size());
    }
    void Unorm(float v, int n) {  // 0..1
        if (n < 24) return U(uint32_t(std::lround(std::clamp(v, 0.f, 1.f) * float((1u << n) - 1))), n);
        uint32_t m = v >= 1 ? 0 : std::bit_cast<uint32_t>(1.f + std::max(v, 0.f)) & 0x7FFFFF;
        bool zero = v < 1 && m == 0;
        B(zero);
        if (!zero) U(m, 23);
    }
    void Snorm(float v, int n) {  // -1..1
        B(v < 0);
        Unorm(std::fabs(v), n - 1);
    }
    void Pos(const Vec3& v) { U(0, 3), F32(v.x), F32(v.y), F32(v.z); }             // absolute
    void Rel(const Vec3& v) { B(true), U(0, 3), F32(v.x), F32(v.y), F32(v.z); }    // absolute, sparse form
    void Quat(float x, float y, float z, float w, int n) {
        B(w < 0);
        for (float c : {x, y, z}) {
            if (n >= 25) {
                Snorm(c, n);
                continue;
            }
            int s = int(std::lround(c * float((1 << (n - 1)) - 1)));
            B(s != 0);
            if (s) U(uint32_t(s), n);
        }
    }
    void Append(const BitWriter& o) {
        for (uint32_t i = 0; i < o.bits_; i++) Put(o.data_[i / 8] >> (7 - i % 8) & 1);
    }
    void Align() {
        while (bits_ % 8) Put(false);
    }

private:
    void Put(bool v) {
        if (bits_ % 8 == 0) data_.push_back(0);
        if (v) data_.back() |= uint8_t(0x80 >> bits_ % 8);
        bits_++;
    }
    std::vector<uint8_t> data_;
    uint32_t bits_ = 0;
};

class BitReader {
public:
    BitReader(const uint8_t* p, uint32_t bits) : p_(p), bits_(bits) {}
    uint32_t U(int n) {
        uint32_t v = 0;
        for (; n; n--, at_++) v = v << 1 | (at_ < bits_ ? p_[at_ / 8] >> (7 - at_ % 8) & 1 : 0);
        return v;
    }

private:
    const uint8_t* p_;
    uint32_t bits_, at_ = 0;
};

// One replicated object. `init` writes what its class reads once, at creation; `update` its change groups, for the
// groups in the mask; `ready` holds an update back while something it refers to is not known to the client yet.
struct Ghost {
    uint16_t id = 0;
    uint8_t type = 0;
    int templ = -1;
    uint32_t dirty = 0;
    enum State { New, Creating, Alive, Dying, Deleting } state = New;
    double sent = 0;
    std::function<void(BitWriter&)> init;
    std::function<void(BitWriter&, uint32_t)> update;
    std::function<uint32_t(uint32_t)> ready;
};

// one client's connection
class Link {
public:
    std::function<void()> on_connected;
    std::function<void(const std::string&)> on_closed;
    std::function<void(int)> on_control;          // the byte the client sends with its pings: its loading progress
    std::function<void(BitWriter&)> write_moves;  // the move stream's section

    bool Open(uint16_t& port);
    void Close();
    void Tick(double now);
    bool up() const { return up_; }

    void Event(uint8_t type, const BitWriter& body = {});  // reliable, in order
    Ghost* Create(uint8_t type, int templ = -1);
    void Destroy(Ghost*& ghost);
    void Reset();  // forget all objects
    void DestroyAll();
    bool Empty() const { return ghosts_.empty(); }
    bool Known(const Ghost* g) const { return g && g->state == Ghost::Alive; }
    uint16_t Ref(const Ghost* g) const { return Known(g) ? g->id : 0; }

private:
    struct Pending {
        uint8_t seq, type;
        BitWriter body;
    };
    struct Sent {
        std::vector<Pending> events;
        std::vector<std::pair<uint16_t, uint32_t>> ghosts;  // id, mask: kCreate, kDelete or update groups
    };
    static constexpr uint32_t kCreate = 0x80000000, kDelete = 0x40000000;

    void Receive(const uint8_t* p, size_t n, double now);
    void Data(const uint8_t* p, size_t n, double now);
    void Result(const Sent& sent, bool ok);
    void SendPacket(uint16_t dest, uint8_t type, const BitWriter& body);
    void SendData(const BitWriter& payload, Sent sent);
    void SendNumbered(const BitWriter& payload);
    void Unjam(double now);
    bool SendApp(double now);
    bool WindowFull() const { return ((tx_ - acked_) & 1023) >= 30; }
    void Wire(std::vector<uint8_t> packet);

    uintptr_t socket_ = ~uintptr_t(0);
    uint8_t addr_[16] = {};
    bool up_ = false, has_addr_ = false;
    int step_ = 0;
    double step_time_ = 0, next_send_ = 0, last_heard_ = 0;
    double next_probe_ = 0;  // while the window is full: when to send a keepalive, and whether one has its number yet
    bool probing_ = false;
    uint16_t client_ = 0;
    uint32_t tx_ = 0, acked_ = 0, rx_ = 0, mask_ = 0;
    uint8_t control_ = 0, event_seq_ = 0;
    uint16_t next_id_ = 1;
    std::deque<Pending> events_;
    uint32_t events_out_ = 0;
    std::map<uint32_t, Sent> inflight_;
    std::map<uint16_t, std::unique_ptr<Ghost>> ghosts_;
};

}  // namespace bots
