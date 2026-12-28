#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>

#include "bots_net.h"
#include "core/log.h"

namespace bots {

namespace {

constexpr uint16_t kServerId = 1;
constexpr uint32_t kMaxBits = 1100 * 8;
enum : uint8_t {
    kChallenge = 1, kConnect = 2, kAccept = 4, kConfirm = 5, kConnected = 6, kRequest = 0xD, kDisconnect = 0xE,
    kCustom = 0xF, kCustomReply = 0x10, kData = 0x14
};

void Checksum(std::vector<uint8_t>& p) {
    uint8_t a = 0, d = 0;
    for (uint8_t c : p) a = uint8_t(a + c), d = uint8_t(d + a);
    uint8_t c = uint8_t(0xFF - d - a);
    p.push_back(c);
    p.push_back(uint8_t(0xFF - c - a));
}

// the header starts with the number of bits used in the last byte, known at the end
std::vector<uint8_t> Finish(const BitWriter& w) {
    std::vector<uint8_t> p = w.bytes();
    p[0] = uint8_t((p[0] & 0x1F) | (w.size() & 7) << 5);
    return p;
}

}  // namespace

bool Link::Open(uint16_t& port) {
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET s = ::socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(0x7F000009);  // loopback only, and not the address the game's own sockets bind
    a.sin_port = htons(port);
    u_long on = 1;
    int len = sizeof a;
    if (s == INVALID_SOCKET || bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a) || ioctlsocket(s, FIONBIO, &on) ||
        getsockname(s, reinterpret_cast<sockaddr*>(&a), &len)) {
        LOGE("bots: the local server could not open its socket (%d)", WSAGetLastError());
        return false;
    }
    int size = 1 << 20;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<char*>(&size), sizeof size);
    socket_ = s;
    port = ntohs(a.sin_port);
    return true;
}

void Link::Close() {
    if (socket_ != ~uintptr_t(0)) closesocket(socket_);
    socket_ = ~uintptr_t(0);
    up_ = false;
}

void Link::Reset() {
    ghosts_.clear();
    inflight_.clear();
    events_.clear();
    events_out_ = 0;
    next_id_ = 1;
    event_seq_ = 0;
}

void Link::DestroyAll() {
    for (auto it = ghosts_.begin(); it != ghosts_.end();) {
        if (it->second->state == Ghost::New) it = ghosts_.erase(it);
        else it->second->state = Ghost::Dying, ++it;
    }
}

void Link::Wire(std::vector<uint8_t> packet) {
    uint16_t n = uint16_t(packet.size());
    packet.insert(packet.begin(), {uint8_t(n), uint8_t(n >> 8)});
    sendto(socket_, reinterpret_cast<const char*>(packet.data()), int(packet.size()), 0,
           reinterpret_cast<const sockaddr*>(addr_), sizeof(sockaddr_in));
}

void Link::SendPacket(uint16_t dest, uint8_t type, const BitWriter& body) {
    BitWriter w;
    w.U(0, 6), w.U(dest, 16), w.U(type, 8);
    w.Append(body);
    Wire(Finish(w));
}

void Link::SendData(const BitWriter& payload, Sent sent) {
    tx_ = (tx_ + 1) & 1023;
    inflight_[tx_] = std::move(sent);
    SendNumbered(payload);
}

// a data packet under the last number given out
void Link::SendNumbered(const BitWriter& payload) {
    BitWriter w;
    w.U(0, 6), w.U(client_, 16), w.U(kData, 8), w.U(tx_, 10), w.U(rx_, 10), w.U(mask_, 32), w.U(0, 6);
    w.Append(payload);
    std::vector<uint8_t> p = Finish(w);
    Checksum(p);
    Wire(std::move(p));
}

// When a whole window of packets is lost, the game has nothing new to acknowledge, so neither side would send again.
// The game takes numbers up to 32 ahead and the window ends at 30: a keepalive with one more number gets through, and
// the answer says which packets were lost. It repeats under the same number until then.
void Link::Unjam(double now) {
    constexpr double kProbeEvery = 0.5;
    if (!WindowFull()) {
        next_probe_ = now + kProbeEvery;
        probing_ = false;
        return;
    }
    if (now < next_probe_) return;
    next_probe_ = now + kProbeEvery;
    BitWriter w;
    w.B(true), w.U(1, 4);
    if (probing_) SendNumbered(w);
    else SendData(w, {});
    probing_ = true;
}

void Link::Receive(const uint8_t* p, size_t n, double now) {
    if (n < 4) return;
    BitReader r(p, uint32_t(n * 8));
    r.U(6);
    uint16_t dest = uint16_t(r.U(16));
    uint8_t type = uint8_t(r.U(8));
    BitWriter w;
    if (type == kData) {
        if (up_ && dest == kServerId && n >= 13) Data(p, n, now);
        return;
    }
    // Each step is answered once a second at most: a repeated answer to an earlier step resets the client.
    int step = type == kRequest ? 1 : type == kCustomReply ? 2 : type == kConnect ? 3 : type == kConfirm ? 4 : 0;
    if (step) {
        if ((step < step_ || (step == 1 && step_ == 1)) && now - step_time_ < 1) return;
        step_ = step, step_time_ = now;
    }
    switch (type) {
        case kRequest:
            w.B(false);
            SendPacket(0, kCustom, w);
            break;
        case kCustomReply:
            w.U(0x1234567, 32);
            SendPacket(0, kChallenge, w);
            break;
        case kConnect:
            w.U(r.U(32), 32), w.U(kServerId, 16), w.U(0, 16);
            SendPacket(0, kAccept, w);
            break;
        case kConfirm: {
            r.U(8), r.U(32);
            uint32_t nonce = r.U(32);
            client_ = uint16_t(r.U(16));
            w.U(8, 8), w.U(nonce, 32), w.U(0xABCDEF, 32);
            SendPacket(client_, kConnected, w);
            if (up_ && now - last_heard_ < 1) break;
            up_ = true;
            tx_ = acked_ = rx_ = mask_ = 0;
            control_ = 0;
            last_heard_ = now;
            Reset();
            on_connected();
            break;
        }
        case kDisconnect:
            if (!up_) break;
            up_ = false;
            on_closed("the game left");
            break;
    }
}

void Link::Result(const Sent& sent, bool ok) {
    if (!sent.events.empty()) {
        if (ok) {
            events_out_ -= uint32_t(sent.events.size());
        } else {
            events_out_ -= uint32_t(sent.events.size());
            events_.insert(events_.begin(), sent.events.begin(), sent.events.end());
        }
    }
    for (auto [id, mask] : sent.ghosts) {
        auto it = ghosts_.find(id);
        if (it == ghosts_.end()) continue;
        Ghost& g = *it->second;
        if (mask & kDelete) {
            if (ok) ghosts_.erase(it);
            else g.state = Ghost::Dying;
        } else if (mask & kCreate) {
            if (g.state == Ghost::Creating) g.state = ok ? Ghost::Alive : Ghost::New;
            if (!ok) g.dirty |= mask & ~kCreate;
        } else if (!ok) {
            g.dirty |= mask;
        }
    }
}

void Link::Data(const uint8_t* p, size_t n, double now) {
    BitReader r(p, uint32_t((n - 2) * 8));
    r.U(30);
    uint32_t seq = r.U(10), ack = r.U(10), mask = r.U(32);
    r.U(6);
    uint32_t d = (seq - rx_) & 1023, a = (ack - acked_) & 1023;
    if (d > 32) return;  // 0: a keepalive, sent under the last number while the game's own window is full
    last_heard_ = now;
    if (a >= 1 && a <= 32) {
        for (int i = int(a) - 1; i >= 0; i--) {
            auto it = inflight_.find((ack - i) & 1023);
            if (it == inflight_.end()) continue;
            Sent sent = std::move(it->second);
            inflight_.erase(it);
            if (!(mask >> i & 1)) LOGI("bots: packet %u was lost", (ack - i) & 1023);
            Result(sent, mask >> i & 1);
        }
        acked_ = ack;
    }
    if (d) mask_ = (d >= 32 ? 0 : mask_ << d) | 1;
    rx_ = seq;
    if (!r.U(1)) return;  // the streams: what the client does is read where it does it, see the hooks in bots.cpp
    if (r.U(4) != 2) return;
    uint8_t echo[8];
    for (uint8_t& b : echo) b = uint8_t(r.U(8));
    int value = int(r.U(8));
    uint8_t counter = uint8_t(r.U(8));
    // the client's control bytes go one at a time, numbered 1, 2 ... 255, 0, 1 ...; a value and number of 0 is none
    bool fresh = (value || counter) && counter == uint8_t(control_ + 1);
    if (fresh) control_ = counter;
    if (!WindowFull()) {
        BitWriter w;
        w.B(true), w.U(3, 4), w.Raw(echo, 8), w.Raw(&now, 8), w.U(control_, 8);
        SendData(w, {});
    }
    if (fresh) on_control(value);
}

void Link::Event(uint8_t type, const BitWriter& body) {
    events_.push_back({uint8_t(event_seq_++ & 15), type, body});
}

Ghost* Link::Create(uint8_t type, int templ) {
    do next_id_ = next_id_ >= 1023 ? 1 : uint16_t(next_id_ + 1);
    while (ghosts_.count(next_id_));
    auto g = std::make_unique<Ghost>();
    g->id = next_id_;
    g->type = type;
    g->templ = templ;
    return (ghosts_[next_id_] = std::move(g)).get();
}

void Link::Destroy(Ghost*& ghost) {
    if (!ghost) return;
    if (ghost->state == Ghost::New) ghosts_.erase(ghost->id);
    else ghost->state = Ghost::Dying;
    ghost = nullptr;
}

// One packet of the streams: moves, events, ghosts. False when nothing is left that would need another one.
bool Link::SendApp(double now) {
    BitWriter w;
    Sent sent;
    w.B(false);
    bool rate = tx_ % 64 == 0;
    w.B(rate);
    if (rate) w.U(100000, 20), w.F31(60);

    BitWriter moves;
    if (write_moves) write_moves(moves);

    BitWriter events;
    while (!events_.empty() && events_out_ < 15 && sent.events.size() < 8) {
        sent.events.push_back(std::move(events_.front()));
        events_.pop_front();
        events_out_++;
    }
    if (!sent.events.empty()) {
        events.U(uint32_t(sent.events.size()), 8);
        for (const Pending& e : sent.events) {
            events.U(e.type, 5);
            events.Append(e.body);
            events.B(true), events.B(true), events.U(e.seq, 4);
        }
    }

    BitWriter deletes, records;
    uint32_t total = 0, deleted = 0;
    bool more = false;
    std::vector<Ghost*> order;
    for (auto& [id, g] : ghosts_) order.push_back(g.get());
    std::stable_sort(order.begin(), order.end(), [](Ghost* a, Ghost* b) {
        bool na = a->state == Ghost::New, nb = b->state == Ghost::New;
        return na != nb ? na : !na && a->sent < b->sent;
    });
    uint32_t used = w.size() + moves.size() + events.size();
    for (Ghost* g : order) {
        if (g->state == Ghost::Dying) {
            deletes.B(true), deletes.U(g->id, 10);
            g->state = Ghost::Deleting;
            sent.ghosts.push_back({g->id, kDelete});
            total++, deleted++;
            continue;
        }
        if (g->state != Ghost::New && g->state != Ghost::Alive) continue;
        uint32_t mask = g->ready ? g->ready(g->dirty) : g->dirty;
        bool create = g->state == Ghost::New;
        if (!create && !mask) continue;
        if (create && g->ready && mask != g->dirty) continue;  // its references must exist first
        if (used + deletes.size() + records.size() > kMaxBits) {
            more = true;
            break;
        }
        records.U(g->id, 10), records.B(create);
        if (create) {
            records.U(g->type, 5), records.B(g->templ >= 0);
            if (g->templ >= 0) {
                records.U(uint32_t(g->templ) & 0xFF, 8);
                if (g->type == 0x10 || g->type == 0x18) records.U(uint32_t(g->templ) >> 8, 8);
            }
            if (g->init) g->init(records);
            g->state = Ghost::Creating;
        }
        if (g->update) g->update(records, mask);
        g->dirty &= ~mask;
        g->sent = now;
        sent.ghosts.push_back({g->id, mask | (create ? kCreate : 0)});
        total++;
    }
    BitWriter ghosts;
    ghosts.B(true), ghosts.F31(float(now)), ghosts.U(total, 10);
    ghosts.Append(deletes);
    if (total > deleted) {
        ghosts.B(false);
        ghosts.U(0, 3);  // the stream's reference position, unused: positions are sent absolute
        ghosts.Append(records);
    }

    w.B(moves.size()), w.B(!sent.events.empty()), w.B(true), w.B(false), w.B(false);
    w.Append(moves), w.Append(events), w.Append(ghosts);
    w.Align();
    SendData(w, std::move(sent));
    return more;
}

void Link::Tick(double now) {
    if (socket_ == ~uintptr_t(0)) return;
    uint8_t buf[4096];
    for (int i = 0; i < 200; i++) {
        sockaddr_in from{};
        int len = sizeof from;
        int n = recvfrom(socket_, reinterpret_cast<char*>(buf), sizeof buf, 0, reinterpret_cast<sockaddr*>(&from), &len);
        if (n < 2) break;
        std::memcpy(addr_, &from, sizeof addr_);
        size_t size = buf[0] | buf[1] << 8;  // the rest is voice
        if (size + 2 <= size_t(n)) Receive(buf + 2, size, now);
    }
    if (!up_) return;
    if (now - last_heard_ > 30) {
        up_ = false;
        on_closed("no answer from the game");
        return;
    }
    Unjam(now);
    if (now < next_send_) return;
    next_send_ = now + 1.0 / 30;
    for (int i = 0; i < 4 && !WindowFull(); i++)
        if (!SendApp(now)) break;
}

}  // namespace bots
