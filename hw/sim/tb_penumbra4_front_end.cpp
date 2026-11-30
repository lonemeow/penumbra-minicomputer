// Verilator testbench for the front end, through penumbra4_front_end_test.
//
// The contract, from the stages' headers and the structure document
// (doc/internals/penumbra4/structure.md, "Behaviours and the parts that
// carry them"):
//
// - IF1 steers, from its sources highest first: WB's redirect, the vector
//   read a trap's redirect starts, EX's misprediction, IF2's relaunch, and
//   the next line. A redirect or a relaunch takes the cycle, launching
//   nothing, and clears the fetch launched a cycle before. IF1 launches
//   nothing while the L1-I is busy, so a relaunch that waits on an access
//   goes out the cycle the access is done, nor while the MMU is busy with
//   an invalidation sweep. A vector read is requested once
//   the L1-I is idle, and its word is the handler's address.
// - IF2 gives the words from a fetch's address to its line's end: those its
//   lookup hit, or for a fetch the L1-I's last access answers, that access's
//   line, or the one word of a word read. A fetch with no word asks for the
//   access and a relaunch; a word read's fetch, and one the queue has no
//   room for, relaunch at the first word they leave. A faulted fetch gives
//   one op, carrying its fault. A flush cancels IF2's access and relaunch.
// - The queue takes a line only when it has room for one, by a registered
//   room, and a flush empties it.
//
// Two checks run side by side. A cycle model of IF1, IF2 and the queue's
// count checks every launch, request, relaunch and enqueue as it happens.
// A stream check, which knows nothing of how fetch works, checks what
// reaches the queue's head: the program's words in order from where the last
// redirect sent fetch, each the op it should be, up to the first one that
// faults. After a fault the stream is wrong-path until WB's trap flushes it.
//
// The program is LLI instructions whose immediates tell their addresses
// apart, over a map that gives each page its cacheability and translation
// fault and each line whether the bus faults it, so every fetch of an
// address has one right answer. The bench plays the L1-I by its contract (a
// lookup's verdict the cycle after its launch, busy from the cycle after a
// request until done, done two or more cycles after the request, and the
// access's result held from its done until the next), the MMU by its (the
// verdict on the cycle after a launch, and a busy now and then, as a sweep
// raises it), and ID, EX and WB: ID takes from the
// head at a rate, EX redirects only for an op ID has taken since the last
// flush, and WB takes a trap a few cycles after ID takes a faulted op, or
// redirects on its own. Every input outside its time carries junk. The
// neighbours answer the RTL's own requests, so one wrong request is
// reported once and the run goes on.

#include <cstdint>
#include <cstdio>
#include "Vpenumbra4_front_end_test.h"

// penumbra4_pkg's op_class_e: the two classes fetch makes here.
static const int OPC_ALU = 0, OPC_TRAP = 10;

// penumbra_pkg's constants the model names.
static const int VEC_BUS_FAULT = 0, VEC_TLB_MISS = 2, VEC_TLB_PROT = 3, VEC_ALIGN = 8;
static const int FAULT_NONE = 0, FAULT_TLB_MISS = 1, FAULT_PROT = 2, FAULT_ALIGN = 3,
                 FAULT_BUS = 4;
static const int ACC_EXEC = 4;
static const int VECTORS = 16;

static const int      LINE_WORDS = 4;
static const int      HEAD_WIDTH = 3;
static const uint32_t RESET_PC   = 0xFFFF0000u;

static long errors = 0, tests = 0;

// xorshift32: deterministic across platforms.
struct Rng {
    uint32_t s = 0xF37C4u;
    uint32_t next() { s ^= s << 13; s ^= s >> 17; s ^= s << 5; return s; }
    int  below(int n)             { return (int)(next() % (uint32_t)n); }
    bool chance(int num, int den) { return below(den) < num; }
};

// ── The program and its memory map ─────────────────────────────────────────

static uint32_t mix(uint32_t x) {
    x ^= x >> 16; x *= 0x7FEB352Du; x ^= x >> 15; x *= 0x846CA68Bu; x ^= x >> 16;
    return x;
}

// Translation keeps the page offset and moves the page, so an access made
// at the virtual address in place of the physical one reads another line.
static const uint32_t TRANSLATE = 0x5A5A5000u;
static uint32_t paddr_of(uint32_t vaddr) { return vaddr ^ TRANSLATE; }
static uint32_t vaddr_of(uint32_t paddr) { return paddr ^ TRANSLATE; }

static bool page_cacheable(uint32_t a) { return mix((a >> 12) ^ 0xCAC4Eu) & 1u; }

static int page_fault(uint32_t a) {
    const uint32_t h = mix((a >> 12) ^ 0xFA017u) % 40u;
    return h == 0 ? FAULT_TLB_MISS : h == 1 ? FAULT_PROT : FAULT_NONE;
}

static bool line_faulty(uint32_t a) { return mix((a >> 4) ^ 0xB05u) % 40u == 0; }

// LLI Rd, #imm16 (Format L, op 0) at a, with Rd and the spare bits from the
// address too; the immediate is the address's tag.
static uint32_t tag_at(uint32_t a)  { return mix(a & ~3u) & 0xFFFFu; }
static uint32_t insn_at(uint32_t a) {
    const uint32_t h  = mix((a & ~3u) ^ 0x1D5u);
    const uint32_t rd = 1u + h % 14u;
    return (1u << 30) | (rd << 22) | (((h >> 8) & 0x3Fu) << 16) | tag_at(a);
}

// Each vector's handler; VEC_EXT_IRQ's is at an address no fetch can take.
static uint32_t handler_of(int vector) {
    return (mix((uint32_t)vector + 0x7ECu) & ~3u) | (vector == 9 ? 2u : 0u);
}

static uint32_t line_base(uint32_t a) { return a & ~15u; }
static int      word_of(uint32_t a)   { return (int)((a >> 2) & 3u); }

struct Fault {
    bool valid;
    int  vector, status_type, access;
};

static int vector_of(int fault_type) {
    switch (fault_type) {
        case FAULT_TLB_MISS: return VEC_TLB_MISS;
        case FAULT_PROT:     return VEC_TLB_PROT;
        case FAULT_ALIGN:    return VEC_ALIGN;
        default:             return VEC_BUS_FAULT;
    }
}

// A fetch's fault follows from its type alone: the vector is the type's, and
// the access is always the fetch's own.
static Fault fetch_fault(int fault_type) {
    return {true, vector_of(fault_type), fault_type, ACC_EXEC};
}
static Fault no_fault() { return {false, 0, FAULT_NONE, 0}; }

static const char* type_name(int fault_type) {
    switch (fault_type) {
        case FAULT_NONE:     return "none";
        case FAULT_TLB_MISS: return "TLB miss";
        case FAULT_PROT:     return "protection";
        case FAULT_ALIGN:    return "alignment";
        case FAULT_BUS:      return "bus";
        default:             return "unknown";
    }
}

// The fault a fetch of pc takes, if any, from the memory map: whether the
// address can be fetched at all, whether its page translates, and whether the
// bus delivers its line. A line the bus faults is never in the L1-I, so every
// fetch of it goes to the bus.
static Fault fetch_fault_at(uint32_t pc) {
    if (pc % 4 != 0) return fetch_fault(FAULT_ALIGN);
    const int translation = page_fault(pc);
    if (translation != FAULT_NONE) return fetch_fault(translation);
    if (line_faulty(pc))           return fetch_fault(FAULT_BUS);
    return no_fault();
}

// ── The cycle model ────────────────────────────────────────────────────────

enum If1State { FETCHING, VECTOR_REQUEST, VECTOR_READ };

struct If1 {
    If1State state;
    uint32_t pc;
    bool     from_access;
    int      vector;
};

struct Slot {
    bool     valid;
    uint32_t pc;
    bool     from_access;
};

struct Relaunch {
    bool     valid;
    uint32_t pc;
    bool     from_access;
};

struct WbRedirect {
    bool     valid, to_vector;
    int      vector;
    uint32_t target;
};

struct ExRedirect {
    bool     valid;
    uint32_t target;
};

// What IF2 reads in a cycle: the verdicts on last cycle's launch, and the
// L1-I's last access, held until the next done.
struct Verdict {
    bool     hit;
    uint32_t line[LINE_WORDS];
    uint32_t paddr;
    bool     cacheable;
    int      fault;
};

struct Held {
    uint32_t line[LINE_WORDS];
    uint32_t word;
    bool     fault;
};

struct If2Out {
    bool     enq;
    int      count;
    bool     miss_req;
    uint32_t miss_addr;
    bool     miss_cacheable;
    Relaunch relaunch;
    Fault    fault;
};

static If2Out if2_model(const Slot& s, const Verdict& v, const Held& h, bool room, bool flush) {
    If2Out o{};
    o.miss_addr      = v.paddr;
    o.miss_cacheable = v.cacheable;
    const int to_end = LINE_WORDS - word_of(s.pc);
    if (s.pc & 3u)                      o.fault = fetch_fault(FAULT_ALIGN);
    else if (v.fault != FAULT_NONE)     o.fault = fetch_fault(v.fault);
    else if (s.from_access && h.fault)  o.fault = fetch_fault(FAULT_BUS);
    if (s.valid) {
        if (!room) {
            o.relaunch = {true, s.pc, s.from_access};
        } else if (o.fault.valid) {
            o.enq = true; o.count = 1;
        } else if (s.from_access) {
            o.enq = true;
            if (v.cacheable) {
                o.count = to_end;
            } else {
                o.count = 1;
                o.relaunch = {to_end != 1, s.pc + 4, false};
            }
        } else if (v.hit) {
            o.enq = true; o.count = to_end;
        } else {
            o.miss_req = true;
            o.relaunch = {true, s.pc, true};
        }
    }
    if (flush) {
        o.miss_req = false;
        o.relaunch = Relaunch{};
    }
    return o;
}

struct If1Out {
    bool     launch;
    bool     vector_req;
    If1      next;
    Slot     slot;
};

static If1Out if1_model(const If1& q, const WbRedirect& wb, const ExRedirect& ex,
                        const Relaunch& rl, bool room, bool busy, bool mmu_busy, bool done,
                        uint32_t word) {
    If1Out o{};
    o.next = q;
    o.slot = {false, q.pc, q.from_access};
    if (wb.valid) {
        o.next.from_access = false;
        if (wb.to_vector) {
            o.next.state  = VECTOR_REQUEST;
            o.next.vector = wb.vector;
        } else {
            o.next.state = FETCHING;
            o.next.pc    = wb.target;
        }
    } else if (q.state == VECTOR_REQUEST) {
        if (!busy) {
            o.vector_req  = true;
            o.next.state  = VECTOR_READ;
        }
    } else if (q.state == VECTOR_READ) {
        if (done) {
            o.next.state = FETCHING;
            o.next.pc    = word;
        }
    } else if (ex.valid) {
        o.next.pc          = ex.target;
        o.next.from_access = false;
    } else if (rl.valid) {
        o.next.pc          = rl.pc;
        o.next.from_access = rl.from_access;
    } else if (!busy && !mmu_busy && room) {
        o.launch           = true;
        o.slot.valid       = true;
        o.next.pc          = line_base(q.pc) + 16;
        o.next.from_access = false;
    }
    return o;
}

// ── The stream ─────────────────────────────────────────────────────────────

// The ops the program gives from base on, which the queue's head must show in
// order. checked is clear once the stream is wrong-path or has already
// failed, until the next flush starts another.
struct Stream {
    bool     checked;
    uint32_t base;
    long     pos;          // ops ID has taken from it
    long     scanned;      // ops whose faults have been looked up
    long     fault_index;  // the first op that faults, or -1 while none is known

    void start(uint32_t at) {
        checked = true; base = at; pos = 0; scanned = 0; fault_index = -1;
    }
    uint32_t pc_of(long i) const { return base + 4u * (uint32_t)i; }

    // Whether op i is one the program gives: it is not past the first fault.
    bool reaches(long i) {
        while (fault_index < 0 && scanned <= i) {
            if (fetch_fault_at(pc_of(scanned)).valid) fault_index = scanned;
            scanned++;
        }
        return fault_index < 0 || i <= fault_index;
    }
};

// ── The bench ──────────────────────────────────────────────────────────────

struct Coverage {
    long launches = 0, hits = 0, line_reads = 0, word_reads = 0;
    long word_read_relaunch = 0, word_read_at_line_end = 0, relaunch_no_room = 0;
    long launch_at_done = 0, vector_reads = 0, vector_read_waited = 0;
    long ex_redirects = 0, wb_targets = 0, wb_vectors = 0, ex_and_wb = 0;
    long held_for_mmu = 0;
    long redirect_during_access = 0, redirect_clears_fetch = 0, enq_in_flush = 0;
    long faults[5] = {};          // align, TLB miss, protection, bus, by IF2
    long align_on_faulted_page = 0, mmu_fault_on_bus_line = 0;
    long ops_checked = 0, resets = 0;
};

struct Bench {
    Vpenumbra4_front_end_test* dut = new Vpenumbra4_front_end_test;
    Rng      rnd;
    Coverage cov;
    long     cycle = 0;
    int      depth = 0;

    // The model.
    If1    if1{FETCHING, RESET_PC, false, 0};
    Slot   slot{};
    int    count = 0;
    bool   room = true;
    Stream stream{};

    // The neighbours.
    bool     launched_last = false;   // the RTL launched in the cycle before
    uint32_t launched_vaddr = 0;
    bool     access_up = false;
    bool     access_vector = false;
    uint32_t access_paddr = 0;
    bool     access_cacheable = false;
    long     done_at = -1;
    long     requested_at = -1;
    Held     held{};
    long     mmu_busy_until = -1;    // the last cycle of the MMU's busy

    // EX and WB.
    long first_take_since_flush = -1;     // for EX: since any flush
    long first_take_since_wb = -1;        // for WB's own redirects
    bool trap_pending = false;
    long trap_due = 0;
    int  trap_vector = 0;
    long empty_cycles = 0;

    // A stretch's character.
    int take_den = 1, hit_den = 3, long_den = 4, redirect_den = 64;

    Bench() {
        dut->eval();
        depth = (int)dut->o_queue_depth;
        stream.start(RESET_PC);
        for (int k = 0; k < LINE_WORDS; k++) held.line[k] = rnd.next();
        held.word = rnd.next();
    }

    // ── Checking ──────────────────────────────────────────────────

    char what[1024];
    int  len = 0;

    void diff(const char* name, uint64_t got, uint64_t want) {
        if (got == want || len > (int)sizeof(what) - 100) return;
        len += snprintf(what + len, sizeof(what) - len, "%s%s: rtl 0x%llx, model 0x%llx",
                        len ? "; " : "", name, (unsigned long long)got,
                        (unsigned long long)want);
    }

    bool report(const char* check) {
        tests++;
        if (!len) return false;
        errors++;
        if (errors <= 10) {
            static const char* const STATES[] = {"fetching", "awaiting the L1-I for a vector",
                                                 "reading a vector"};
            printf("  FAIL cycle %ld [%s]: %s\n", cycle, check, what);
            printf("        IF1 %s at 0x%08x%s; IF2 %s 0x%08x%s; queue %d of %d\n",
                   STATES[if1.state], if1.pc, if1.from_access ? " from the access" : "",
                   slot.valid ? "fetching" : "empty, last", slot.pc,
                   slot.from_access ? " from the access" : "", count, depth);
        }
        len = 0;
        return true;
    }

    // An op at the head, by what tells it apart: where it was fetched, and
    // either the word's immediate or the fault its fetch took.
    struct HeadOp {
        uint32_t pc;
        int      op_class;
        uint32_t imm;
        Fault    fault;
    };

    HeadOp rtl_head(int k) {
        return {dut->o_head_pc[k], (int)((dut->o_head_class >> (4 * k)) & 0xF),
                dut->o_head_imm[k],
                {(bool)((dut->o_head_fault_valid >> k) & 1),
                 (int)((dut->o_head_fault_vector >> (4 * k)) & 0xF),
                 (int)((dut->o_head_fault_status_type >> (4 * k)) & 0xF),
                 (int)((dut->o_head_fault_access >> (3 * k)) & 0x7)}};
    }

    static HeadOp expected_op(uint32_t pc) {
        const Fault fault = fetch_fault_at(pc);
        return {pc, fault.valid ? OPC_TRAP : OPC_ALU, tag_at(pc), fault};
    }

    static bool same_op(const HeadOp& a, const HeadOp& b) {
        if (a.pc != b.pc || a.op_class != b.op_class || a.fault.valid != b.fault.valid)
            return false;
        if (!a.fault.valid) return a.imm == b.imm;
        return a.fault.vector == b.fault.vector && a.fault.status_type == b.fault.status_type
            && a.fault.access == b.fault.access;
    }

    static void describe_op(const char* who, const HeadOp& op) {
        if (op.fault.valid) {
            const int a = op.fault.access;
            printf("        %-6s the fault of a fetch at 0x%08x: vector %d, type %s, access %s\n",
                   who, op.pc, op.fault.vector, type_name(op.fault.status_type),
                   a == ACC_EXEC ? "execute" : a == 2 ? "write" : a == 1 ? "read" : "none");
        } else if (op.op_class == OPC_ALU) {
            printf("        %-6s LLI #0x%04x, fetched at 0x%08x\n", who, op.imm, op.pc);
        } else {
            printf("        %-6s an op of class %d, fetched at 0x%08x\n", who, op.op_class, op.pc);
        }
    }

    // The head against the stream: each op there is the next the program
    // gives, the op its word decodes to or the fault its fetch takes. One
    // wrong op is reported once: the stream stops being checked until a
    // flush starts the next.
    void check_head() {
        for (int k = 0; k < HEAD_WIDTH; k++) {
            const bool valid = (dut->o_head_valid >> k) & 1;
            if (!valid || !stream.checked || !stream.reaches(stream.pos + k)) continue;
            const HeadOp want = expected_op(stream.pc_of(stream.pos + k));
            const HeadOp got  = rtl_head(k);
            cov.ops_checked++;
            tests++;
            if (same_op(got, want)) continue;
            errors++;
            stream.checked = false;
            if (errors <= 10) {
                printf("  FAIL cycle %ld [the stream at the queue's head]: op %ld from 0x%08x,"
                       " at head[%d]\n", cycle, stream.pos + k, stream.base, k);
                describe_op("rtl:", got);
                describe_op("model:", want);
                describe_address(want.pc);
            }
            return;
        }
    }

    // What the memory map says of an address, so a wrong op can be traced
    // to its cause without decoding the map by hand.
    static void describe_address(uint32_t pc) {
        static const char* const TRANSLATION[] = {"translates", "misses in the TLB",
                                                  "violates protection"};
        const int f = page_fault(pc);
        printf("        0x%08x is %s; its page is %s and %s; the bus %s its line\n", pc,
               (pc & 3u) ? "misaligned" : "aligned",
               page_cacheable(pc) ? "cacheable" : "uncacheable",
               TRANSLATION[f == FAULT_TLB_MISS ? 1 : f == FAULT_PROT ? 2 : 0],
               line_faulty(pc) ? "faults" : "delivers");
    }

    // ── One cycle ─────────────────────────────────────────────────

    void run_cycle(bool rst) {
        // The neighbours' answers this cycle.
        const bool busy = access_up && cycle < done_at;
        const bool done = access_up && cycle == done_at;
        if (done) {
            const uint32_t vaddr = vaddr_of(access_paddr);
            for (int k = 0; k < LINE_WORDS; k++) held.line[k] = rnd.next();
            if (access_vector) {
                held.word  = handler_of((int)(access_paddr >> 2) & (VECTORS - 1));
                held.fault = false;
            } else if (access_cacheable) {
                for (int k = 0; k < LINE_WORDS; k++)
                    held.line[k] = insn_at(line_base(vaddr) + 4u * (uint32_t)k);
                held.word  = held.line[word_of(vaddr)];
                held.fault = line_faulty(vaddr);
            } else {
                held.line[word_of(vaddr)] = insn_at(vaddr);
                held.word  = insn_at(vaddr);
                held.fault = line_faulty(vaddr);
            }
            access_up = false;
        }

        Verdict v{};
        if (launched_last) {
            const uint32_t a = launched_vaddr;
            v.paddr     = paddr_of(a);
            v.cacheable = page_cacheable(a);
            v.fault     = page_fault(a);
            // Only a cacheable line the bus delivers is in the L1-I, and a
            // page that does not translate gives no hit to trust.
            const bool can_hit = v.cacheable && !line_faulty(a);
            v.hit = v.fault != FAULT_NONE ? rnd.chance(1, 2)
                                          : can_hit && rnd.below(hit_den) == 0;
            for (int k = 0; k < LINE_WORDS; k++)
                v.line[k] = v.hit ? insn_at(line_base(a) + 4u * (uint32_t)k) : rnd.next();
        } else {
            v.hit = rnd.chance(1, 2);
            for (int k = 0; k < LINE_WORDS; k++) v.line[k] = rnd.next();
            v.paddr = rnd.next();
            v.cacheable = rnd.chance(1, 2);
            v.fault = rnd.below(5);
        }

        // EX and WB.
        WbRedirect wb{};
        ExRedirect ex{};
        if (!rst) {
            if (trap_pending && cycle >= trap_due) {
                wb = {true, true, trap_vector, 0};
            } else if (first_take_since_wb >= 0 && cycle - first_take_since_wb >= 3
                       && rnd.below(redirect_den * 2) == 0) {
                if (rnd.chance(1, 2)) wb = {true, true, rnd.below(VECTORS), 0};
                else                  wb = {true, false, 0, target()};
            }
            if (first_take_since_flush >= 0 && cycle > first_take_since_flush
                && rnd.below(redirect_den) == 0)
                ex = {true, target()};
        }
        const bool flush = wb.valid || ex.valid;

        // The MMU's busy: a sweep's, now and then, for a few cycles or many.
        if (!rst && cycle > mmu_busy_until && rnd.below(256) == 0)
            mmu_busy_until = cycle + rnd.below(rnd.chance(1, 4) ? 64 : 8);
        const bool mmu_busy = !rst && cycle <= mmu_busy_until;

        drive(rst, wb, ex, v, busy, mmu_busy, done, 0);
        const bool take = !rst && (dut->o_head_valid & 1) && rnd.below(take_den) == 0;
        if (take) drive(rst, wb, ex, v, busy, mmu_busy, done, 1);

        // The registers the model and the RTL hold. After a mismatch the
        // model goes on from the RTL's, so one wrong step is reported once.
        if (!rst) {
            diff("IF1's pc", dut->o_launch_vaddr, if1.pc);
            diff("IF2's slot valid", dut->o_slot_valid, slot.valid);
            if (slot.valid) {
                diff("IF2's slot pc", dut->o_slot_pc, slot.pc);
                diff("IF2's slot from_access", dut->o_slot_from_access, slot.from_access);
            }
            diff("room", dut->o_room, room);
            for (int k = 0; k < HEAD_WIDTH; k++)
                diff("head valid", (dut->o_head_valid >> k) & 1, k < count);
            if (report("the registers")) {
                if1.pc = dut->o_launch_vaddr;
                slot = {(bool)dut->o_slot_valid, dut->o_slot_pc, (bool)dut->o_slot_from_access};
                room = dut->o_room;
            }
            check_head();
        }

        // The model's decisions.
        const If2Out o2 = if2_model(slot, v, held, room, flush);
        const If1Out o1 = if1_model(if1, wb, ex, o2.relaunch, room, busy, mmu_busy, done,
                                    held.word);

        if (!rst) {
            diff("launch", dut->o_launch, o1.launch);
            if (o1.launch) diff("launch vaddr", dut->o_launch_vaddr, if1.pc);
            diff("vector request", dut->o_vector_req, o1.vector_req);
            if (o1.vector_req) diff("vector address", dut->o_vector_addr, (uint64_t)if1.vector * 4);
            report("IF1");

            diff("miss request", dut->o_miss_req, o2.miss_req);
            if (o2.miss_req) {
                diff("miss address", dut->o_miss_addr, o2.miss_addr);
                diff("miss cacheable", dut->o_miss_cacheable, o2.miss_cacheable);
            }
            diff("relaunch", dut->o_relaunch_valid, o2.relaunch.valid);
            if (o2.relaunch.valid) {
                diff("relaunch pc", dut->o_relaunch_pc, o2.relaunch.pc);
                diff("relaunch from_access", dut->o_relaunch_from_access, o2.relaunch.from_access);
            }
            diff("enqueue", dut->o_enq, o2.enq);
            if (o2.enq) diff("enqueue count", dut->o_enq_count, (uint64_t)o2.count);
            report("IF2");

            // The L1-I's protocol: one request at a time, none while busy,
            // and no launch while busy.
            const bool req = dut->o_miss_req || dut->o_vector_req;
            diff("two requests", dut->o_miss_req && dut->o_vector_req, 0);
            diff("a request while busy", req && busy, 0);
            diff("a launch while busy", dut->o_launch && busy, 0);
            report("the L1-I's protocol");

            count_coverage(o1, o2, wb, ex, flush, busy, done, v);
            if (if1.state == FETCHING && !wb.valid && !ex.valid && !o2.relaunch.valid && !busy
                && room && mmu_busy)
                cov.held_for_mmu++;

            empty_cycles = (dut->o_head_valid & 1) ? 0 : empty_cycles + 1;
            if (empty_cycles == 400) {
                printf("  FAIL cycle %ld [progress]: the queue has been empty for %ld cycles\n",
                       cycle, empty_cycles);
                errors++;
                tests++;
            }
        }

        // What the RTL asked of its neighbours, which they answer.
        const bool     launched    = !rst && dut->o_launch;
        const uint32_t launch_addr = dut->o_launch_vaddr;
        const bool     miss_req    = !rst && dut->o_miss_req;
        const bool     vector_req  = !rst && dut->o_vector_req;
        const uint32_t miss_addr   = dut->o_miss_addr;
        const bool     miss_cache  = dut->o_miss_cacheable;
        const uint32_t vector_addr = dut->o_vector_addr;
        const bool     head_fault  = dut->o_head_fault_valid & 1;
        const int      head_vector = (int)(dut->o_head_fault_vector & 0xF);

        tick();

        if (rst) {
            if1 = {FETCHING, RESET_PC, false, 0};
            slot = Slot{};
            count = 0;
            room = true;
            stream.start(RESET_PC);
            launched_last = false;
            access_up = false;
            done_at = -1;
            mmu_busy_until = -1;
            trap_pending = false;
            first_take_since_flush = first_take_since_wb = -1;
            empty_cycles = 0;
            cov.resets++;
            cycle++;
            return;
        }

        // The model's registers.
        if1  = o1.next;
        slot = o1.slot;
        count = flush ? 0 : count + (o2.enq ? o2.count : 0) - (take ? 1 : 0);
        room  = depth - count >= LINE_WORDS;

        // ID, EX and WB.
        if (take && !flush) {
            if (first_take_since_flush < 0) first_take_since_flush = cycle;
            if (first_take_since_wb < 0)    first_take_since_wb = cycle;
            if (head_fault && !trap_pending) {
                trap_pending = true;
                trap_due     = cycle + 3 + rnd.below(4);
                trap_vector  = head_vector;
            }
            stream.pos++;
        }
        if (flush) {
            first_take_since_flush = -1;
            if (wb.valid) {
                first_take_since_wb = -1;
                trap_pending = false;
                stream.start(wb.to_vector ? handler_of(wb.vector) : wb.target);
            } else {
                stream.start(ex.target);
            }
        }

        // The neighbours take this cycle's requests.
        launched_last  = launched;
        launched_vaddr = launch_addr;
        if (miss_req || vector_req) {
            access_up        = true;
            access_vector    = vector_req;
            access_paddr     = vector_req ? vector_addr : miss_addr;
            access_cacheable = !vector_req && miss_cache;
            requested_at     = cycle;
            done_at          = cycle + 2 + (rnd.below(long_den) == 0 ? 2 + rnd.below(16)
                                                                    : rnd.below(2));
        }
        cycle++;
    }

    uint32_t target() {
        const uint32_t t = rnd.next();
        return rnd.chance(1, 16) ? t : (t & ~3u);
    }

    void drive(bool rst, const WbRedirect& wb, const ExRedirect& ex, const Verdict& v,
               bool busy, bool mmu_busy, bool done, int taken) {
        dut->i_rst          = rst;
        dut->i_wb_valid     = wb.valid;
        dut->i_wb_to_vector = wb.valid ? wb.to_vector : rnd.chance(1, 2);
        dut->i_wb_vector    = (CData)(wb.valid ? wb.vector : rnd.below(VECTORS));
        dut->i_wb_target    = wb.valid ? wb.target : rnd.next();
        dut->i_ex_valid     = ex.valid;
        dut->i_ex_target    = ex.valid ? ex.target : rnd.next();
        dut->i_hit          = v.hit;
        for (int k = 0; k < LINE_WORDS; k++) dut->i_line[k] = v.line[k];
        dut->i_paddr        = v.paddr;
        dut->i_cacheable    = v.cacheable;
        dut->i_fault        = (CData)v.fault;
        dut->i_busy         = busy;
        dut->i_mmu_busy     = mmu_busy;
        dut->i_done         = done;
        for (int k = 0; k < LINE_WORDS; k++) dut->i_access_line[k] = held.line[k];
        dut->i_access_word  = held.word;
        dut->i_access_fault = held.fault;
        dut->i_taken        = (CData)taken;
        dut->eval();
    }

    void tick() {
        dut->i_clk = 1; dut->eval();
        dut->i_clk = 0; dut->eval();
    }

    // ── Coverage ──────────────────────────────────────────────────

    void count_coverage(const If1Out& o1, const If2Out& o2, const WbRedirect& wb,
                        const ExRedirect& ex, bool flush, bool busy, bool done,
                        const Verdict& v) {
        if (o1.launch) {
            cov.launches++;
            if (done && if1.from_access) cov.launch_at_done++;
        }
        if (o1.vector_req) cov.vector_reads++;
        if (if1.state == VECTOR_REQUEST && busy && !wb.valid) cov.vector_read_waited++;
        if (slot.valid && !flush && room) {
            if (o2.fault.valid) {
                const int f = o2.fault.status_type;
                cov.faults[f == FAULT_ALIGN ? 0 : f == FAULT_TLB_MISS ? 1 : f == FAULT_PROT ? 2 : 3]++;
                if (f == FAULT_ALIGN && page_fault(slot.pc) != FAULT_NONE) cov.align_on_faulted_page++;
                if ((f == FAULT_TLB_MISS || f == FAULT_PROT) && line_faulty(slot.pc))
                    cov.mmu_fault_on_bus_line++;
            } else if (slot.from_access) {
                if (v.cacheable) cov.line_reads++;
                else if (o2.relaunch.valid) cov.word_read_relaunch++;
                else cov.word_read_at_line_end++;
                cov.word_reads += !v.cacheable;
            } else if (v.hit) {
                cov.hits++;
            }
        }
        if (slot.valid && !room && !flush) cov.relaunch_no_room++;
        if (ex.valid) cov.ex_redirects++;
        if (wb.valid) (wb.to_vector ? cov.wb_vectors : cov.wb_targets)++;
        if (ex.valid && wb.valid) cov.ex_and_wb++;
        if (flush && (busy || done)) cov.redirect_during_access++;
        if (flush && slot.valid) cov.redirect_clears_fetch++;
        if (flush && o2.enq) cov.enq_in_flush++;
    }

    void require(const char* what, long count) {
        tests++;
        if (count == 0) {
            errors++;
            printf("  FAIL [coverage]: never %s\n", what);
        }
    }

    void report_coverage() {
        printf("  launches %ld: hits %ld, line reads %ld, word reads %ld (relaunched %ld, at a"
               " line's end %ld), relaunched for room %ld, launched at done %ld\n",
               cov.launches, cov.hits, cov.line_reads, cov.word_reads, cov.word_read_relaunch,
               cov.word_read_at_line_end, cov.relaunch_no_room, cov.launch_at_done);
        printf("  redirects: EX %ld, WB to an address %ld, to a vector %ld, both at once %ld;"
               " during an access %ld; clearing a fetch %ld; with an enqueue %ld\n",
               cov.ex_redirects, cov.wb_targets, cov.wb_vectors, cov.ex_and_wb,
               cov.redirect_during_access, cov.redirect_clears_fetch, cov.enq_in_flush);
        printf("  vector reads %ld, waited for the L1-I %ld; faults: alignment %ld, TLB miss"
               " %ld, protection %ld, bus %ld; alignment on a faulted page %ld, translation on"
               " a bus-faulted line %ld\n",
               cov.vector_reads, cov.vector_read_waited, cov.faults[0], cov.faults[1],
               cov.faults[2], cov.faults[3], cov.align_on_faulted_page, cov.mmu_fault_on_bus_line);
        printf("  launches held for the MMU %ld; ops checked at the head %ld; resets %ld\n",
               cov.held_for_mmu, cov.ops_checked, cov.resets);

        require("hit", cov.hits);
        require("read a line", cov.line_reads);
        require("read a word and relaunched behind it", cov.word_read_relaunch);
        require("read a line's last word", cov.word_read_at_line_end);
        require("relaunched for the queue's room", cov.relaunch_no_room);
        require("launched a relaunch at its access's done", cov.launch_at_done);
        require("read a vector", cov.vector_reads);
        require("held a vector read for the L1-I", cov.vector_read_waited);
        require("held a launch for the MMU", cov.held_for_mmu);
        require("took EX's redirect", cov.ex_redirects);
        require("took WB's redirect to an address", cov.wb_targets);
        require("took WB's redirect to a vector", cov.wb_vectors);
        require("had EX and WB redirect at once", cov.ex_and_wb);
        require("redirected during an access", cov.redirect_during_access);
        require("cleared a fetch with a redirect", cov.redirect_clears_fetch);
        require("enqueued in a flushing cycle", cov.enq_in_flush);
        require("faulted a misaligned fetch", cov.faults[0]);
        require("faulted a TLB miss", cov.faults[1]);
        require("faulted a protection violation", cov.faults[2]);
        require("faulted a bus error", cov.faults[3]);
        require("faulted a misaligned fetch on a page that faults", cov.align_on_faulted_page);
        require("faulted a translation on a line the bus faults", cov.mmu_fault_on_bus_line);
    }
};

int main(int argc, char** argv) {
    Verilated::commandArgs(argc, argv);
    Bench b;

    // Reset, held two cycles.
    b.run_cycle(true);
    b.run_cycle(true);

    static const int TAKE_DENS[]     = {1, 2, 8};
    static const int HIT_DENS[]      = {1, 3, 1000};
    static const int LONG_DENS[]     = {1000, 4, 1};
    static const int REDIRECT_DENS[] = {16, 128};
    for (int stretch = 0; stretch < 216; stretch++) {
        b.take_den     = TAKE_DENS[stretch % 3];
        b.hit_den      = HIT_DENS[(stretch / 3) % 3];
        b.long_den     = LONG_DENS[(stretch / 9) % 3];
        b.redirect_den = REDIRECT_DENS[(stretch / 27) % 2];
        for (int c = 0; c < 4096; c++) b.run_cycle(b.rnd.chance(1, 100000));
    }
    b.report_coverage();

    printf("penumbra4_front_end: %ld/%ld checks passed\n", tests - errors, tests);
    if (errors) printf("  *** %ld FAILED ***\n", errors);

    b.dut->final();
    delete b.dut;
    return errors ? 1 : 0;
}
