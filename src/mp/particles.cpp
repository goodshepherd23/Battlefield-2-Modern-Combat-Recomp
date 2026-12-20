// The particle system compiles each behaviour of an effect (colour, size, flash over a particle's life) to x86 while a
// level loads. That code is not in the XBE, so it was never recompiled. The game's own fallback, an interpreter
// (2AB950), leaves out the operations that only know how to write code: their results stayed whatever was in memory,
// which made some effects wrong and a grenade's flash never end. The compiler runs as it should here, and what it
// wrote is run by the small interpreter below. It writes straight line code in few instruction forms, SSE and x87
// arithmetic on one block of numbers and calls into the game.
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/log.h"
#include "cpu/x86_ops.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"
#include "xdk/hle.h"

using namespace kernel;

namespace {

enum Kind : uint8_t {
    kPushReg, kPopReg, kPushImm, kMovRegImm, kMovMemImm, kMovRegMem, kMovMemReg, kMovRegReg, kCall, kRet,
    kFArith, kFArithSt, kFArithPop, kFld, kFst, kFstp, kFldSt, kFxch, kFstpSt, kFConst, kFUnary,
    kLoad128, kStore128, kLoad32, kStore32, kMoveSs, kPacked, kScalar, kShuffle, kUnpackLow,
};

struct Op {
    Kind kind;
    uint8_t sub;   // the operation's own number
    uint8_t reg;   // destination or source register
    int8_t base;   // memory: the register it is relative to, -1 none
    uint8_t rm;    // register operand
    bool mem;      // the operand is memory
    uint32_t disp;
    uint32_t imm;
};

using Program = std::vector<Op>;

// Decodes one program. False on anything not known: the game then uses its interpreter for it, as before.
bool Decode(const uint8_t* code, uint32_t at, uint32_t size, Program& out) {
    uint32_t i = 0;
    auto left = [&](uint32_t n) { return size - i >= n && i <= size; };
    auto imm32 = [&] {
        uint32_t v;
        std::memcpy(&v, code + i, 4);
        i += 4;
        return v;
    };
    auto modrm = [&](Op& op) {
        if (!left(1)) return false;
        uint8_t m = code[i++], mod = m >> 6;
        op.reg = (m >> 3) & 7, op.rm = m & 7;
        if (mod == 3) return true;
        op.mem = true;
        if (op.rm == 4) return false;  // an index register
        op.base = int8_t(op.rm);
        if (mod == 0 && op.rm == 5) {
            op.base = -1;
            mod = 2;
        }
        if (!left(mod == 2 ? 4 : mod)) return false;
        if (mod == 1) op.disp = uint32_t(int32_t(int8_t(code[i++])));
        if (mod == 2) op.disp = imm32();
        return true;
    };
    while (i < size) {
        Op op{};
        op.base = -1;
        uint8_t b = code[i++];
        bool scalar = b == 0xF3;
        if (scalar) {
            if (!left(2) || code[i] != 0x0F) return false;
            b = code[i++];
        }
        if (b == 0x0F) {
            if (!left(1)) return false;
            uint8_t o = code[i++];
            if (!modrm(op)) return false;
            switch (o) {
                case 0x10:
                case 0x28: op.kind = !scalar ? kLoad128 : op.mem ? kLoad32 : kMoveSs; break;
                case 0x11:
                case 0x29:
                    op.kind = scalar ? kStore32 : kStore128;
                    if (!op.mem) {  // between registers, the other way round
                        std::swap(op.reg, op.rm);
                        op.kind = scalar ? kMoveSs : kLoad128;
                    }
                    break;
                case 0x51: case 0x52: case 0x53: case 0x58: case 0x59: case 0x5C: case 0x5D: case 0x5E: case 0x5F:
                    op.kind = scalar ? kScalar : kPacked, op.sub = o;
                    break;
                case 0x54: case 0x55: case 0x56: case 0x57:
                    if (scalar) return false;
                    op.kind = kPacked, op.sub = o;
                    break;
                case 0x14:
                    if (scalar) return false;
                    op.kind = kUnpackLow;
                    break;
                case 0xC6:
                    if (scalar || !left(1)) return false;
                    op.kind = kShuffle, op.imm = code[i++];
                    break;
                default: return false;
            }
            if (scalar && o >= 0x28 && o <= 0x29) return false;
        } else if (b >= 0x50 && b <= 0x57) {
            op.kind = kPushReg, op.reg = b & 7;
        } else if (b >= 0x58 && b <= 0x5F) {
            op.kind = kPopReg, op.reg = b & 7;
        } else if (b >= 0xB8 && b <= 0xBF) {
            if (!left(4)) return false;
            op.kind = kMovRegImm, op.reg = b & 7, op.imm = imm32();
        } else if (b == 0x6A) {
            if (!left(1)) return false;
            op.kind = kPushImm, op.imm = uint32_t(int32_t(int8_t(code[i++])));
        } else if (b == 0x68) {
            if (!left(4)) return false;
            op.kind = kPushImm, op.imm = imm32();
        } else if (b == 0xC7) {
            if (!modrm(op) || op.reg != 0 || !left(4)) return false;
            op.imm = imm32();
            op.kind = op.mem ? kMovMemImm : kMovRegImm;
            op.reg = op.rm;
        } else if (b == 0x8B || b == 0x89) {
            if (!modrm(op)) return false;
            if (!op.mem && b == 0x89) std::swap(op.reg, op.rm);
            op.kind = !op.mem ? kMovRegReg : b == 0x8B ? kMovRegMem : kMovMemReg;
        } else if (b == 0xE8) {
            if (!left(4)) return false;
            uint32_t rel = imm32();
            op.kind = kCall, op.imm = at + i + rel, op.disp = at + i;
        } else if (b == 0xC3) {
            op.kind = kRet;
            out.push_back(op);
            return i == size;
        } else if (b == 0xD8) {
            if (!modrm(op) || op.reg == 2 || op.reg == 3) return false;
            op.kind = op.mem ? kFArith : kFArithSt, op.sub = op.reg;
        } else if (b == 0xDE) {
            if (!modrm(op) || op.mem || op.reg == 2 || op.reg == 3) return false;
            // with the register as the destination the codes of the two subtractions and divisions trade places
            op.kind = kFArithPop, op.sub = op.reg >= 4 ? op.reg ^ 1 : op.reg;
        } else if (b == 0xDD) {
            if (!modrm(op) || op.mem || op.reg != 3) return false;
            op.kind = kFstpSt;
        } else if (b == 0xD9) {
            if (!modrm(op)) return false;
            if (op.mem) {
                if (op.reg != 0 && op.reg != 2 && op.reg != 3) return false;
                op.kind = op.reg == 0 ? kFld : op.reg == 2 ? kFst : kFstp;
            } else if (op.reg == 0) {
                op.kind = kFldSt;
            } else if (op.reg == 1) {
                op.kind = kFxch;
            } else {
                op.sub = uint8_t(0xC0 | op.reg << 3 | op.rm);
                switch (op.sub) {
                    case 0xE8: case 0xEB: case 0xEE: op.kind = kFConst; break;
                    case 0xE0: case 0xE1: case 0xFA: case 0xFC: case 0xFE: case 0xFF: op.kind = kFUnary; break;
                    default: return false;
                }
            }
        } else {
            return false;
        }
        out.push_back(op);
    }
    return false;  // no return at its end
}

double Arith(uint8_t sub, double a, double b) {
    switch (sub) {
        case 0: return a + b;
        case 1: return a * b;
        case 4: return a - b;
        case 5: return b - a;
        case 6: return a / b;
        default: return b / a;
    }
}

float One(uint8_t sub, float a, float b) {
    switch (sub) {
        case 0x51: return std::sqrt(b);
        case 0x52: return 1.0f / std::sqrt(b);
        case 0x53: return 1.0f / b;
        case 0x58: return a + b;
        case 0x59: return a * b;
        case 0x5C: return a - b;
        case 0x5D: return a < b ? a : b;
        case 0x5E: return a / b;
        default: return a > b ? a : b;
    }
}

void Run(const Program& program, X86Context& ctx, uint8_t* base) {
    auto reg = [&](uint8_t r) -> uint32_t& {
        switch (r) {
            case 0: return ctx.eax;
            case 1: return ctx.ecx;
            case 2: return ctx.edx;
            case 3: return ctx.ebx;
            case 4: return ctx.esp;
            case 5: return ctx.ebp;
            case 6: return ctx.esi;
            default: return ctx.edi;
        }
    };
    double st[8] = {};
    uint32_t top = 0;  // values on the x87 stack, the last one is st(0)
    auto push = [&](double v) { st[top++ & 7] = v; };
    auto pop = [&] { return st[--top & 7]; };
    auto s = [&](uint32_t i) -> double& { return st[(top - 1 - i) & 7]; };
    for (const Op& op : program) {
        uint32_t at = op.mem ? (op.base >= 0 ? reg(uint8_t(op.base)) : 0) + op.disp : 0;
        auto f32 = [&] {
            uint32_t u = R32(at);
            float f;
            std::memcpy(&f, &u, 4);
            return f;
        };
        auto put32 = [&](float f) {
            uint32_t u;
            std::memcpy(&u, &f, 4);
            W32(at, u);
        };
        auto wide = [&] {
            X86Xmm v;
            if (!op.mem) return ctx.xmm[op.rm];
            for (uint32_t i = 0; i < 4; i++) v.u[i] = R32(at + 4 * i);
            return v;
        };
        switch (op.kind) {
            case kPushReg: {
                uint32_t v = reg(op.reg);
                ctx.esp -= 4;
                W32(ctx.esp, v);
                break;
            }
            case kPopReg: {
                uint32_t v = R32(ctx.esp);
                ctx.esp += 4;
                reg(op.reg) = v;
                break;
            }
            case kPushImm:
                ctx.esp -= 4;
                W32(ctx.esp, op.imm);
                break;
            case kMovRegImm: reg(op.reg) = op.imm; break;
            case kMovMemImm: W32(at, op.imm); break;
            case kMovRegMem: reg(op.reg) = R32(at); break;
            case kMovMemReg: W32(at, reg(op.reg)); break;
            case kMovRegReg: reg(op.reg) = reg(op.rm); break;
            case kCall:
                ctx.esp -= 4;
                W32(ctx.esp, op.disp);
                x86_icall(ctx, base, op.imm);
                break;
            case kRet: return;
            case kFArith: s(0) = Arith(op.sub, s(0), f32()); break;
            case kFArithSt: s(0) = Arith(op.sub, s(0), s(op.rm)); break;
            case kFArithPop:
                s(op.rm) = Arith(op.sub, s(op.rm), s(0));
                pop();
                break;
            case kFld: push(f32()); break;
            case kFst: put32(float(s(0))); break;
            case kFstp: put32(float(pop())); break;
            case kFldSt: push(s(op.rm)); break;
            case kFxch: std::swap(s(0), s(op.rm)); break;
            case kFstpSt:
                s(op.rm) = s(0);
                pop();
                break;
            case kFConst: push(op.sub == 0xE8 ? 1.0 : op.sub == 0xEB ? 3.14159265358979323846 : 0.0); break;
            case kFUnary:
                switch (op.sub) {
                    case 0xE0: s(0) = -s(0); break;
                    case 0xE1: s(0) = std::fabs(s(0)); break;
                    case 0xFA: s(0) = std::sqrt(s(0)); break;
                    case 0xFC: s(0) = std::nearbyint(s(0)); break;
                    case 0xFE: s(0) = std::sin(s(0)); break;
                    default: s(0) = std::cos(s(0)); break;
                }
                break;
            case kLoad128: ctx.xmm[op.reg] = wide(); break;
            case kStore128:
                for (uint32_t i = 0; i < 4; i++) W32(at + 4 * i, ctx.xmm[op.reg].u[i]);
                break;
            case kLoad32:
                ctx.xmm[op.reg] = X86Xmm{};
                ctx.xmm[op.reg].f[0] = f32();
                break;
            case kStore32: put32(ctx.xmm[op.reg].f[0]); break;
            case kMoveSs: ctx.xmm[op.reg].u[0] = ctx.xmm[op.rm].u[0]; break;
            case kPacked: {
                X86Xmm b = wide(), &a = ctx.xmm[op.reg];
                for (int i = 0; i < 4; i++) {
                    switch (op.sub) {
                        case 0x54: a.u[i] &= b.u[i]; break;
                        case 0x55: a.u[i] = ~a.u[i] & b.u[i]; break;
                        case 0x56: a.u[i] |= b.u[i]; break;
                        case 0x57: a.u[i] ^= b.u[i]; break;
                        default: a.f[i] = One(op.sub, a.f[i], b.f[i]); break;
                    }
                }
                break;
            }
            case kScalar: {
                float& a = ctx.xmm[op.reg].f[0];
                a = One(op.sub, a, op.mem ? f32() : ctx.xmm[op.rm].f[0]);
                break;
            }
            case kShuffle: {
                X86Xmm a = ctx.xmm[op.reg], b = wide();
                ctx.xmm[op.reg].u[0] = a.u[op.imm & 3];
                ctx.xmm[op.reg].u[1] = a.u[op.imm >> 2 & 3];
                ctx.xmm[op.reg].u[2] = b.u[op.imm >> 4 & 3];
                ctx.xmm[op.reg].u[3] = b.u[op.imm >> 6 & 3];
                break;
            }
            case kUnpackLow: {
                X86Xmm a = ctx.xmm[op.reg], b = wide();
                ctx.xmm[op.reg] = {.u = {a.u[0], b.u[0], a.u[1], b.u[1]}};
                break;
            }
        }
    }
}

std::shared_mutex g_lock;
std::unordered_map<uint32_t, std::shared_ptr<const Program>> g_programs;  // by the address of the code

}  // namespace

// The compiler's last step: the code is put in its place (+8, +4 bytes) and its calls are pointed at their targets.
X86_EXTERN_FUNC(__imp__sub_002AFB20);
X86_FUNC(sub_002AFB20) {
    uint32_t self = ctx.ecx;
    __imp__sub_002AFB20(ctx, base);
    if (!(ctx.eax & 0xFF)) return;
    uint32_t at = R32(self + 8), size = R32(self + 4);
    auto program = std::make_shared<Program>();
    if (at && Decode(static_cast<const uint8_t*>(HostPtr(at)), at, size, *program)) {
        std::unique_lock lock(g_lock);
        g_programs[at] = std::move(program);
        return;
    }
    if (static std::atomic<int> n{0}; n++ < 4) LOGE("particles: a behaviour of %u bytes uses code not known here, the game's interpreter runs it", size);
    ctx.eax &= ~0xFFu;
}

X86_EXTERN_FUNC(__imp__sub_002AF6F0);
X86_FUNC(sub_002AF6F0) {  // a compiled behaviour goes away
    if (uint32_t at = R32(ctx.ecx + 8)) {
        std::unique_lock lock(g_lock);
        g_programs.erase(at);
    }
    __imp__sub_002AF6F0(ctx, base);
}

X86_EXTERN_FUNC(__imp__sub_002AB9A0);
X86_FUNC(sub_002AB9A0) {  // runs one: the block of numbers, and a second argument in ebx
    uint32_t compiled = R32(ctx.ecx + 0x34);
    if (!compiled) return __imp__sub_002AB9A0(ctx, base);
    std::shared_ptr<const Program> program;
    {
        std::shared_lock lock(g_lock);
        auto it = g_programs.find(R32(compiled + 8));
        if (it != g_programs.end()) program = it->second;
    }
    uint32_t esp = ctx.esp, numbers = R32(esp + 4), second = R32(esp + 8);
    if (program) {
        uint32_t eax = ctx.eax, ebx = ctx.ebx, ecx = ctx.ecx, edx = ctx.edx;
        ctx.eax = numbers, ctx.ebx = second, ctx.edx = 0;
        Run(*program, ctx, base);
        ctx.eax = eax, ctx.ebx = ebx, ctx.ecx = ecx, ctx.edx = edx;
    } else {
        if (static std::atomic<int> n{0}; n++ < 4) LOGE("particles: compiled code at %X was never seen", R32(compiled + 8));
    }
    ctx.esp = esp + 12;  // the return address and two arguments
}
