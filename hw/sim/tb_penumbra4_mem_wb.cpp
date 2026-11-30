// Verilator testbench for MEM1, MEM2 and WB, through penumbra4_mem_wb_test.
//
// The contract, from the three stages' headers and the structure document
// (doc/internals/penumbra4/structure.md, "Behaviours and the parts that
// carry them" and "The stage contract"):
//
// - MEM1 gives an access its byte lanes and a store its data in them,
//   faults a misaligned access unless it carries a fault already, and
//   launches the access's translation and lookup as its pair leaves. An
//   RDSYS or a WRSYS with no fault asks its device as its pair leaves.
// - MEM2 takes the verdicts on that launch. A translation fault is the
//   access's; a load that hits takes the word; a cacheable store goes on
//   the store side as the pair leaves, and is done; any other access goes
//   to the L1-D as the pair leaves, and the pair waits in MEM2's register
//   until the L1-D's done puts the word, or a bus fault, into it. A store
//   waits in MEM1's register while the store buffer is full, whatever its
//   verdict. A sysreg op takes its device's answer, or the
//   illegal-instruction trap when the device is not built.
// - WB decides from MEM2's register and registers every effect, so each
//   lands a cycle later: the register and status writes, the redirect and
//   its flush, the retirement and program end. An op that faults takes its
//   trap and changes nothing else, and a fault that carries an address
//   goes to the MMU's fault registers: a fetch's at the op's PC, an
//   access's at its address, with FAULT_STATUS composed from the fault's
//   type and access and the mode the op ran in, except a deferred bus
//   fault's, which reports no mode; its trap also tells the uncore it was
//   taken. WB holds while the pair waits on its access, and in the cycle
//   it decides a flush, so the pair behind stays where the flush clears it
//   and makes no access.
// - A held stage keeps its pair, and a flush clears every stage.
//
// The model runs beside the RTL a cycle at a time: EX's register, which
// the bench drives, the three stage registers and WB's effects.
//
// The bench plays each neighbour by its contract, answering what the RTL
// asked for rather than what the model expected, so one wrong request is
// reported once and the run goes on. The MMU's and the
// L1-D's verdicts on a launch arrive the cycle after it and hold while the
// launched access waits in MEM1's register. A device's answer arrives the
// cycle after its request and holds the same way. The L1-D's done comes two
// or more cycles after the request, with its word and fault. In every other
// cycle those inputs carry junk, so a stage that read one out of its time
// would take junk. The store buffer is full from the cycle after a store
// enters until its write completes, some cycles later.
//
// The op stream follows control flow, since WB stops the simulation on an
// op that commits where control did not go: each op's PC is where the one
// before it goes, and after a flush, where WB redirected (anywhere, after a
// trap, whose handler only fetch knows). Ops are shaped as decode, ID and
// EX make them: destinations only on the classes that write them, and
// faults only where a stage before MEM1 raises one, the trap op ID issues
// for a deferred bus fault among them.

#include <cstdint>
#include <cstdio>
#include "Vpenumbra4_mem_wb_test.h"

// penumbra4_pkg's op_class_e, in its order.
enum OpClass { OPC_ALU, OPC_MEM, OPC_BRANCH, OPC_FUNIT, OPC_RDSPR, OPC_WRSPR,
               OPC_RDSYS, OPC_WRSYS, OPC_IRQ_MASK, OPC_ERET, OPC_TRAP,
               OP_CLASSES };

static const char* const CLASS_NAMES[OP_CLASSES] = {
    "ALU", "MEM", "BRANCH", "FUNIT", "RDSPR", "WRSPR", "RDSYS", "WRSYS",
    "IRQ_MASK", "ERET", "TRAP"
};

// penumbra_pkg's constants the model names.
static const int REG_LR = 13, REG_SP = 14;
static const int PHYS_SSP = 15;
static const int SPR_SR = 3, SPR_USP = 2;
static const int COND_AL = 0x0, COND_BL = 0xF;
static const int SZ_BYTE = 0, SZ_HALF = 1, SZ_WORD = 2;
static const int VEC_BUS_FAULT = 0, VEC_TLB_MISS = 2, VEC_TLB_PROT = 3, VEC_PRIV = 4,
                 VEC_SYSCALL = 5, VEC_BREAK = 6, VEC_ILLEGAL = 7, VEC_ALIGN = 8,
                 VEC_ARITH = 10;
static const int FAULT_NONE = 0, FAULT_TLB_MISS = 1, FAULT_PROT = 2, FAULT_ALIGN = 3,
                 FAULT_BUS = 4, FAULT_DEFERRED_BUS = 5;
static const int ACC_READ = 1, ACC_WRITE = 2, ACC_EXEC = 4;

static long errors = 0, tests = 0;

// xorshift32: deterministic across platforms.
struct Rng {
    uint32_t s = 0x3E3B0Bu;
    uint32_t next() { s ^= s << 13; s ^= s >> 17; s ^= s << 5; return s; }
    int  below(int n)             { return (int)(next() % (uint32_t)n); }
    bool chance(int num, int den) { return below(den) < num; }
};

// ── The slot, as the stages carry it ───────────────────────────────────────

struct Ref {
    bool en, user;
    int  index;
};

struct Fault {
    bool valid;
    int  vector, status_type, access;
};

struct Slot {
    bool     valid;
    uint32_t tag;
    int      op_class;
    bool     store;
    int      size;
    bool     sign_extend;
    Ref      dst, dst2;
    bool     writes_flags;
    int      spr;
    bool     irq_enable;
    uint32_t pc;
    int      cond;
    bool     indirect;
    uint32_t target;
    int      sysdev, sysreg;
    Fault    fault;
    uint32_t a, b, result, result2;
    int      flags;
    uint32_t addr;
    int      byte_en;
    uint32_t wdata;
    bool     pending;   // access_pending
    bool     waited;    // its access is done: the bench's, for coverage
};

// A redirect is one of three kinds, and each leaves fields the others use
// unread: none at all; to the handler a vector names, whose address fetch
// reads from the vector table, so there is no target; or to an address,
// with no vector. Build one only through the helpers below.
struct Redirect {
    bool     valid, to_vector;
    int      vector;
    uint32_t target;
};

static Redirect no_redirect()               { return {false, false, 0, 0}; }
static Redirect to_handler(int vector)      { return {true, true, vector, 0}; }
static Redirect to_address(uint32_t target) { return {true, false, 0, target}; }

// What WB gives the MMU's fault registers.
struct FaultRecord {
    bool     valid;
    uint32_t addr, status;
};

// WB's registered effects.
struct Effects {
    bool     committed;
    uint32_t tag, pc;
    Fault    fault;
    bool     write_en[2];
    int      write_phys[2];
    uint32_t write_value[2];
    bool     flags_en;
    int      flags;
    bool     trap;
    uint32_t epc;
    bool     eret;
    bool     spr_en;
    int      spr;
    uint32_t spr_value;
    bool     irq_mask_en, irq_enable;
    Redirect redirect;
    bool     flush;
    FaultRecord fault_record;
    bool     deferred_taken;
    int      retire_count;
    bool     prog_end;
};

// ── The reference model ────────────────────────────────────────────────────

static int access_of(bool store) { return store ? ACC_WRITE : ACC_READ; }

static bool is_sysreg(int op_class) {
    return op_class == OPC_RDSYS || op_class == OPC_WRSYS;
}

// Each translation fault type has its vector (penumbra_pkg's fault_vec_of).
static int vector_of(int fault_type) {
    switch (fault_type) {
        case FAULT_TLB_MISS: return VEC_TLB_MISS;
        case FAULT_PROT:     return VEC_TLB_PROT;
        case FAULT_ALIGN:    return VEC_ALIGN;
        default:             return VEC_BUS_FAULT;
    }
}

// The byte lanes an access of size takes at addr; little-endian, so the
// byte at addr[1:0] = 0 is lane 0, bits 7:0.
static int lanes_of(uint32_t addr, int size) {
    switch (size) {
        case SZ_BYTE: return 1 << (addr & 3u);
        case SZ_HALF: return (addr & 2u) ? 0xC : 0x3;
        default:      return 0xF;
    }
}

// A store's data repeated into every lane its size can take.
static uint32_t replicated(uint32_t b, int size) {
    switch (size) {
        case SZ_BYTE: return (b & 0xFFu) * 0x01010101u;
        case SZ_HALF: return (b & 0xFFFFu) * 0x00010001u;
        default:      return b;
    }
}

// A loaded value from the word that holds it, extended to 32 bits.
static uint32_t extracted(uint32_t word, uint32_t addr, int size, bool sign_extend) {
    switch (size) {
        case SZ_BYTE: {
            uint32_t v = (word >> (8 * (addr & 3u))) & 0xFFu;
            return (sign_extend && (v & 0x80u)) ? v | 0xFFFFFF00u : v;
        }
        case SZ_HALF: {
            uint32_t v = (word >> (16 * ((addr >> 1) & 1u))) & 0xFFFFu;
            return (sign_extend && (v & 0x8000u)) ? v | 0xFFFF0000u : v;
        }
        default:
            return word;
    }
}

static bool misaligned(uint32_t addr, int size) {
    return (size == SZ_HALF && (addr & 1u)) || (size == SZ_WORD && (addr & 3u));
}

// R14 names SSP in supervisor mode, unless the reference names USP itself.
static int phys_of(const Ref& r, bool supervisor) {
    return (r.index == REG_SP && supervisor && !r.user) ? PHYS_SSP : r.index;
}

static bool cond_holds(int cond, int flags) {
    const bool n = flags & 1, z = (flags >> 1) & 1, c = (flags >> 2) & 1, v = (flags >> 3) & 1;
    switch (cond) {
        case 0x0: return true;
        case 0x1: return z;
        case 0x2: return !z;
        case 0x3: return c;
        case 0x4: return !c;
        case 0x5: return n;
        case 0x6: return !n;
        case 0x7: return v;
        case 0x8: return !v;
        case 0x9: return c && !z;
        case 0xA: return !c || z;
        case 0xB: return n == v;
        case 0xC: return n != v;
        case 0xD: return !z && (n == v);
        case 0xE: return z || (n != v);
        default:  return true;   // BL
    }
}

// Where control goes after an op that does not trap or redirect: a taken
// transfer to its target, src_a's value for JMP and JALR.
static uint32_t destination(const Slot& s) {
    if (s.op_class != OPC_BRANCH) return s.pc + 4;
    if (s.indirect)               return s.a;
    return cond_holds(s.cond, s.flags) ? s.target : s.pc + 4;
}

// Whether WB redirects fetch when it commits s, and where. epc is EPC as
// the status holds it in the cycle WB decides.
static Redirect redirect_of(const Slot& s, uint32_t epc) {
    if (s.fault.valid) {
        return to_handler(s.fault.vector);
    }
    if (s.op_class == OPC_ERET) {
        return to_address(epc);
    }
    if (s.op_class == OPC_WRSYS) {
        return to_address(s.pc + 4);
    }
    return no_redirect();
}

// WB's decision on MEM2's register, which lands a cycle later.
static Effects decide(const Slot& s, bool commits, bool supervisor, uint32_t epc) {
    Effects e{};
    const bool retires = commits && !s.fault.valid;
    e.committed      = commits;
    e.tag            = s.tag;
    e.pc             = s.pc;
    e.fault          = s.fault;
    e.write_en[0]    = retires && s.dst.en;
    e.write_phys[0]  = phys_of(s.dst, supervisor);
    e.write_value[0] = s.result;
    e.write_en[1]    = retires && s.dst2.en;
    e.write_phys[1]  = phys_of(s.dst2, supervisor);
    e.write_value[1] = s.result2;
    // ERET's SR is ESR's image whole, the flags among it.
    e.flags_en       = retires && s.writes_flags && s.op_class != OPC_ERET;
    e.flags          = s.flags;
    e.trap           = commits && s.fault.valid;
    e.epc            = s.pc;
    e.eret           = retires && s.op_class == OPC_ERET;
    e.spr_en         = retires && s.op_class == OPC_WRSPR && s.spr != SPR_USP;
    e.spr            = s.spr;
    e.spr_value      = s.result;
    e.irq_mask_en    = retires && s.op_class == OPC_IRQ_MASK;
    e.irq_enable     = s.irq_enable;
    e.redirect       = commits ? redirect_of(s, epc) : no_redirect();
    e.flush          = e.redirect.valid;
    // FAULT_STATUS: the type in bits 3:0, the access's R, W and X in 10:8,
    // and the user mode in 11, which a deferred bus fault leaves clear
    // (doc/system/mmu.md).
    const bool deferred = s.fault.status_type == FAULT_DEFERRED_BUS;
    const bool user     = !supervisor && !deferred;
    e.fault_record   = {e.trap && s.fault.status_type != FAULT_NONE,
                        s.fault.access == ACC_EXEC ? s.pc : s.addr,
                        (uint32_t)s.fault.status_type | ((uint32_t)s.fault.access << 8)
                            | ((user ? 1u : 0u) << 11)};
    e.deferred_taken = e.trap && deferred;
    e.retire_count   = retires ? 1 : 0;
    e.prog_end       = e.trap && s.fault.vector == VEC_BREAK;
    return e;
}

// ── The neighbours ─────────────────────────────────────────────────────────

struct Verdict {
    uint32_t paddr;
    bool     cacheable;
    int      fault;
    bool     hit;
    uint32_t word;
};

struct Answer {
    uint32_t rdata;
    bool     unbuilt;
};

// ── Describing a cycle for a failure report ────────────────────────────────

static void describe(const char* where, const Slot& s) {
    if (!s.valid) { printf("        %s: empty\n", where); return; }
    printf("        %s: #%u %s pc 0x%08x", where, s.tag, CLASS_NAMES[s.op_class], s.pc);
    if (s.op_class == OPC_MEM)
        printf(" %s size %d addr 0x%08x", s.store ? "store" : "load", s.size, s.addr);
    if (s.dst.en)  printf(" dst R%d%s", s.dst.index, s.dst.user ? "(user)" : "");
    if (s.dst2.en) printf(" dst2 R%d", s.dst2.index);
    if (s.fault.valid) printf(" fault %d", s.fault.vector);
    if (s.pending) printf(" waiting on its access");
    printf("\n");
}

// ── The bench ──────────────────────────────────────────────────────────────

template <typename Wide>
static void fill_junk(Wide& w, int bits, Rng& rnd) {
    const int words = (int)(sizeof(w) / sizeof(w[0]));
    for (int i = 0; i < words; i++) {
        int left = bits - 32 * i;
        uint32_t mask = left >= 32 ? 0xFFFFFFFFu : left <= 0 ? 0u : (1u << left) - 1u;
        w[i] = rnd.next() & mask;
    }
}

struct Coverage {
    long committed[OP_CLASSES] = {};
    long load_hits = 0, load_accesses = 0, store_accesses = 0;
    long latency[3] = {};             // done 2, 3, or more cycles after the request
    long bus_fault_load = 0, bus_fault_store = 0;
    long translation_fault = 0, align_fault = 0, earlier_fault_kept = 0;
    long access_held_behind_trap = 0; // a flush decided while an access waits in MEM1
    long back_to_back_access = 0;     // a request in the cycle after a waited access commits
    long ex_held_valid = 0;
    long rdsys = 0, sysreg_unbuilt = 0;
    long write_ssp = 0, write_usp = 0, write_dst2 = 0;
    long eret = 0, wrsys = 0, prog_end = 0, resets = 0;
    long record_fetch = 0, record_access = 0, trap_unrecorded = 0;
    long store_side = 0;              // cacheable stores that entered the store buffer
    long room_cacheable = 0, room_uncacheable = 0, room_faulted = 0;  // waits for room, by verdict
    long entered_as_room_came = 0;    // a store entered the cycle the buffer had room again
    long deferred_taken = 0, deferred_in_user = 0;
};

struct Bench {
    Vpenumbra4_mem_wb_test* dut = new Vpenumbra4_mem_wb_test;
    Rng      rnd;
    Coverage cov;
    long     cycle = 0;

    // The model's registers.
    Slot    ex{}, m1{}, m2{};
    Effects effects{};

    // The status WB reads: it changes only behind a flush.
    bool     supervisor = true;
    uint32_t epc = 0;

    // The neighbours.
    bool     verdict_live = false;   // the access in MEM1's register launched
    Verdict  verdict{};
    bool     answer_live = false;    // the sysreg op in MEM1's register asked
    Answer   answer{};
    long     done_at = -1;           // the cycle the L1-D's done comes, if an access is up
    long     requested_at = -1;
    long     full_until = -1;        // the last cycle the store buffer is full

    // The front end: the next op's PC and tag.
    uint32_t next_pc = 0;
    uint32_t next_tag = 1;

    // A stretch's character.
    int bubble_den = 4;     // one cycle in bubble_den gives EX's register no op
    int hit_den = 3;        // one load in hit_den hits
    int long_den = 4;       // one access in long_den takes long

    Bench() {
        epc = rnd.next() & ~3u;
        next_pc = rnd.next() & ~3u;
        ex = junk_slot();
    }

    // ── Stimulus ──────────────────────────────────────────────────

    Ref none() { return {false, rnd.chance(1, 2), rnd.below(16)}; }

    Ref gpr() {
        int index = rnd.chance(1, 4) ? REG_SP : 1 + rnd.below(14);
        return {true, false, index};
    }

    Fault junk_fault() {
        return {false, rnd.below(16), rnd.below(16), rnd.below(8)};
    }

    Slot junk_slot() {
        Slot s{};
        s.valid = false;
        s.tag = rnd.next();
        s.op_class = rnd.below(OP_CLASSES);
        s.store = rnd.chance(1, 2);
        s.size = rnd.below(3);
        s.sign_extend = rnd.chance(1, 2);
        s.dst = none();
        s.dst2 = none();
        s.writes_flags = rnd.chance(1, 2);
        s.spr = rnd.below(8);
        s.irq_enable = rnd.chance(1, 2);
        s.pc = rnd.next();
        s.cond = rnd.below(16);
        s.indirect = rnd.chance(1, 2);
        s.target = rnd.next();
        s.sysdev = rnd.below(16);
        s.sysreg = rnd.below(16);
        s.fault = junk_fault();
        s.a = rnd.next(); s.b = rnd.next();
        s.result = rnd.next(); s.result2 = rnd.next();
        s.flags = rnd.below(16);
        s.addr = rnd.next();
        return s;
    }

    int gen_class() {
        static const int WEIGHTS[OP_CLASSES] = {30, 35, 10, 5, 3, 3, 3, 3, 2, 2, 4};
        int total = 0;
        for (int w : WEIGHTS) total += w;
        int r = rnd.below(total);
        for (int c = 0; c < OP_CLASSES; c++) {
            if (r < WEIGHTS[c]) return c;
            r -= WEIGHTS[c];
        }
        return OPC_ALU;
    }

    // An op at pc, as the stages before MEM1 hand it on.
    Slot gen_op(uint32_t pc) {
        Slot s = junk_slot();
        s.valid = true;
        s.tag = next_tag++;
        s.pc = pc;
        s.op_class = gen_class();
        s.dst = none();
        s.dst2 = none();
        s.writes_flags = false;
        switch (s.op_class) {
            case OPC_ALU:
                if (rnd.chance(4, 5)) s.dst = gpr();
                s.writes_flags = rnd.chance(2, 3);
                break;
            case OPC_MEM: {
                s.store = rnd.chance(2, 5);
                const uint32_t align = s.size == SZ_WORD ? 3u : s.size == SZ_HALF ? 1u : 0u;
                if (rnd.chance(7, 8)) s.addr &= ~align;
                if (!s.store) s.dst = gpr();
                // No stage before MEM1 faults an access today, but a stage
                // sets a fault only while none is set, whoever set it.
                if (rnd.chance(1, 32)) s.fault = {true, VEC_ILLEGAL, FAULT_NONE, 0};
                break;
            }
            case OPC_BRANCH:
                s.indirect = rnd.chance(1, 4);
                s.target = rnd.next() & ~3u;
                s.a = rnd.next() & ~3u;
                if ((!s.indirect && s.cond == COND_BL) || (s.indirect && rnd.chance(1, 2)))
                    s.dst = {true, false, REG_LR};
                break;
            case OPC_FUNIT:
                s.dst = gpr();
                if (rnd.chance(1, 2)) s.dst2 = gpr();
                s.writes_flags = true;
                if (rnd.chance(1, 16)) s.fault = {true, VEC_ARITH, FAULT_NONE, 0};
                break;
            case OPC_RDSPR:
                s.dst = gpr();
                break;
            case OPC_WRSPR:
                // There is no direct SR write: decode traps WRSPR SR.
                while (s.spr == SPR_SR) s.spr = rnd.below(8);
                if (s.spr == SPR_USP) s.dst = {true, true, REG_SP};
                break;
            case OPC_RDSYS:
                s.dst = gpr();
                break;
            case OPC_ERET:
                s.writes_flags = true;
                break;
            case OPC_TRAP:
                // ID's trap op for a deferred bus fault carries the write's
                // physical address in the slot's.
                if (rnd.chance(1, 6)) {
                    s.fault = {true, VEC_BUS_FAULT, FAULT_DEFERRED_BUS, ACC_WRITE};
                } else {
                    static const int VECS[] = {VEC_SYSCALL, VEC_BREAK, VEC_ILLEGAL,
                                               VEC_TLB_MISS, VEC_BUS_FAULT};
                    const int  v     = VECS[rnd.below(5)];
                    const bool fetch = v == VEC_TLB_MISS || v == VEC_BUS_FAULT;
                    const int  type  = !fetch ? FAULT_NONE
                                     : v == VEC_TLB_MISS ? FAULT_TLB_MISS : FAULT_BUS;
                    s.fault = {true, v, type, fetch ? ACC_EXEC : 0};
                }
                break;
            default:
                break;
        }
        // ID faults a privileged op in user mode.
        if (s.op_class >= OPC_RDSPR && s.op_class <= OPC_ERET && !supervisor && !s.fault.valid
            && rnd.chance(1, 2))
            s.fault = {true, VEC_PRIV, FAULT_NONE, 0};
        return s;
    }

    Slot next_ex() {
        if (rnd.below(bubble_den) == 0) return junk_slot();
        Slot s = gen_op(next_pc);
        next_pc = destination(s);
        return s;
    }

    // The verdict on the access s launched.
    Verdict gen_verdict(const Slot& s) {
        Verdict v;
        v.paddr     = rnd.next();
        v.cacheable = rnd.chance(1, 2);
        v.fault     = FAULT_NONE;
        if (rnd.chance(1, 16)) v.fault = rnd.chance(1, 2) ? FAULT_TLB_MISS : FAULT_PROT;
        v.hit       = rnd.below(hit_den) == 0;
        v.word      = rnd.next();
        (void)s;
        return v;
    }

    // How long a store's write keeps the store buffer full.
    int gen_write_latency() {
        if (rnd.below(long_den) == 0) return 4 + rnd.below(12);
        return 1 + rnd.below(3);
    }

    int gen_latency() {
        if (rnd.below(long_den) == 0) return 4 + rnd.below(12);
        return 2 + rnd.below(2);
    }

    // ── Driving the wrapper ───────────────────────────────────────

    void drive(bool rst, bool done, uint32_t done_word, bool done_fault, bool store_full) {
        fill_junk(dut->i_ex_junk, (int)dut->o_pair_bits, rnd);
        dut->i_rst               = rst;
        dut->i_ex_valid          = ex.valid;
        dut->i_tag               = ex.tag;
        dut->i_op_class          = (CData)ex.op_class;
        dut->i_store             = ex.store;
        dut->i_size              = (CData)ex.size;
        dut->i_sign_extend       = ex.sign_extend;
        dut->i_dst_en            = ex.dst.en;
        dut->i_dst_user          = ex.dst.user;
        dut->i_dst_index         = (CData)ex.dst.index;
        dut->i_dst2_en           = ex.dst2.en;
        dut->i_dst2_user         = ex.dst2.user;
        dut->i_dst2_index        = (CData)ex.dst2.index;
        dut->i_writes_flags      = ex.writes_flags;
        dut->i_spr               = (CData)ex.spr;
        dut->i_irq_enable        = ex.irq_enable;
        dut->i_pc                = ex.pc;
        dut->i_cond              = (CData)ex.cond;
        dut->i_indirect          = ex.indirect;
        dut->i_target            = ex.target;
        dut->i_sysdev            = (CData)ex.sysdev;
        dut->i_sysreg            = (CData)ex.sysreg;
        dut->i_fault_valid       = ex.fault.valid;
        dut->i_fault_vector      = (CData)ex.fault.vector;
        dut->i_fault_status_type = (CData)ex.fault.status_type;
        dut->i_fault_access      = (CData)ex.fault.access;
        dut->i_a                 = ex.a;
        dut->i_b                 = ex.b;
        dut->i_result            = ex.result;
        dut->i_result2           = ex.result2;
        dut->i_flags             = (CData)ex.flags;
        dut->i_addr              = ex.addr;

        if (!verdict_live) verdict = {rnd.next(), rnd.chance(1, 2), rnd.below(16),
                                      rnd.chance(1, 2), rnd.next()};
        dut->i_paddr     = verdict.paddr;
        dut->i_cacheable = verdict.cacheable;
        dut->i_fault     = (CData)verdict.fault;
        dut->i_hit       = verdict.hit;
        dut->i_word      = verdict.word;

        if (!answer_live) answer = {rnd.next(), rnd.chance(1, 2)};
        dut->i_sysreg_rdata   = answer.rdata;
        dut->i_sysreg_unbuilt = answer.unbuilt;

        dut->i_access_done  = done;
        dut->i_access_word  = done ? done_word : rnd.next();
        dut->i_access_fault = done ? done_fault : rnd.chance(1, 2);

        dut->i_store_full = store_full;

        dut->i_supervisor = supervisor;
        dut->i_epc        = epc;
        dut->eval();
    }

    void tick() {
        dut->i_clk = 1; dut->eval();
        dut->i_clk = 0; dut->eval();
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

    void report(const char* check) {
        tests++;
        if (!len) return;
        errors++;
        if (errors <= 10) {
            printf("  FAIL cycle %ld [%s]: %s\n", cycle, check, what);
            describe("EX", ex);
            describe("MEM1", m1);
            describe("MEM2", m2);
        }
        len = 0;
    }

    // The RTL's redirect, read as its kind: a field the kind leaves unused
    // carries whatever WB loaded, so it is not read.
    Redirect rtl_redirect() {
        if (!dut->o_redirect_valid)    return no_redirect();
        if (dut->o_redirect_to_vector) return to_handler((int)dut->o_redirect_vector);
        return to_address((uint32_t)dut->o_redirect_target);
    }

    void check_effects() {
        const Effects& e = effects;
        diff("committed.x.valid", dut->o_committed_x_valid, 0);
        diff("committed.y.valid", dut->o_committed_valid, e.committed);
        if (e.committed) {
            diff("committed tag", dut->o_committed_tag, e.tag);
            diff("committed pc", dut->o_committed_pc, e.pc);
            diff("committed fault.valid", dut->o_committed_fault_valid, e.fault.valid);
            if (e.fault.valid) {
                diff("committed fault.vector", dut->o_committed_fault_vector, (uint64_t)e.fault.vector);
                diff("committed fault.status_type", dut->o_committed_fault_status_type,
                     (uint64_t)e.fault.status_type);
                // The access names the MMU's fault, so it means nothing without one.
                if (e.fault.status_type != FAULT_NONE)
                    diff("committed fault.access", dut->o_committed_fault_access,
                         (uint64_t)e.fault.access);
            }
        }
        for (int p = 0; p < 2; p++) {
            char name[32];
            snprintf(name, sizeof(name), "write[%d].en", p);
            diff(name, (dut->o_write_en >> p) & 1, e.write_en[p]);
            if (!e.write_en[p]) continue;
            snprintf(name, sizeof(name), "write[%d].phys", p);
            diff(name, (dut->o_write_phys >> (4 * p)) & 0xF, (uint64_t)e.write_phys[p]);
            snprintf(name, sizeof(name), "write[%d].value", p);
            diff(name, (uint32_t)(dut->o_write_value >> (32 * p)), e.write_value[p]);
        }
        diff("flags_en", dut->o_flags_en, e.flags_en);
        if (e.flags_en) diff("flags", dut->o_flags, (uint64_t)e.flags);
        diff("trap", dut->o_trap, e.trap);
        if (e.trap) diff("epc", dut->o_epc, e.epc);
        diff("eret", dut->o_eret, e.eret);
        diff("spr_en", dut->o_spr_en, e.spr_en);
        if (e.spr_en) {
            diff("spr", dut->o_spr, (uint64_t)e.spr);
            diff("spr_value", dut->o_spr_value, e.spr_value);
        }
        diff("irq_mask_en", dut->o_irq_mask_en, e.irq_mask_en);
        if (e.irq_mask_en) diff("irq_enable", dut->o_irq_enable, e.irq_enable);
        diff("redirect.valid", dut->o_redirect_valid, e.redirect.valid);
        if (e.redirect.valid) {
            diff("redirect.to_vector", dut->o_redirect_to_vector, e.redirect.to_vector);
            if (e.redirect.to_vector)
                diff("redirect.vector", dut->o_redirect_vector, (uint64_t)e.redirect.vector);
            else
                diff("redirect.target", dut->o_redirect_target, e.redirect.target);
        }
        diff("flush", dut->o_flush, e.flush);
        diff("fault_record.valid", dut->o_fault_record_valid, e.fault_record.valid);
        if (e.fault_record.valid) {
            diff("fault_record.addr", dut->o_fault_record_addr, e.fault_record.addr);
            diff("fault_record.status", dut->o_fault_record_status, e.fault_record.status);
        }
        diff("deferred_taken", dut->o_deferred_taken, e.deferred_taken);
        diff("retire_count", dut->o_retire_count, (uint64_t)e.retire_count);
        diff("prog_end", dut->o_prog_end, e.prog_end);
        report("WB's effects");
    }

    // ── One cycle ─────────────────────────────────────────────────

    void run_cycle(bool rst) {
        const bool     done       = !rst && done_at == cycle;
        const uint32_t done_word  = rnd.next();
        const bool     done_fault = rnd.chance(1, 8);
        const bool     store_full = !rst && cycle <= full_until;
        drive(rst, done, done_word, done_fault, store_full);

        if (!rst) check_effects();

        // WB decides from MEM2's register; a flush landing this cycle, the
        // one it decided last cycle, stops every decision and departure.
        // Once checked, the RTL's flush and hold are the ones the bench
        // goes on with, so the two cannot drift apart after a mismatch.
        const bool    flush_q = rst ? effects.flush : (bool)dut->o_flush;
        const Redirect landing = rst ? effects.redirect : rtl_redirect();
        const bool    commits = m2.valid && !m2.pending && !flush_q;
        const Effects next    = decide(m2, commits, supervisor, epc);
        bool          hold    = (m2.valid && m2.pending) || next.flush;   // WB's, on MEM2
        if (!rst) {
            diff("WB's hold", dut->o_wb_hold, hold);
            report("WB's hold");
            hold = dut->o_wb_hold;
        }

        // A store in MEM1's register waits while the store buffer is full,
        // whatever its verdict: MEM2 holds MEM1, and EX with it.
        const bool m1_access = m1.valid && m1.op_class == OPC_MEM && !m1.fault.valid;
        const bool room_wait = m1_access && m1.store && store_full;
        bool       m1_hold   = hold || room_wait;
        if (!rst) {
            diff("MEM1's hold", dut->o_ex_hold, m1_hold);
            report("MEM1's hold");
            m1_hold = dut->o_ex_hold;
        }

        // MEM2's verdicts on the slot in MEM1's register.
        const bool mem2_leaving = m1.valid && !m1_hold && !flush_q;
        Slot m2_in = m1;
        bool needs_access = false, enters_store_side = false;
        if (m1_access) {
            if (!verdict_live) printf("  bench: an access in MEM1 with no verdict\n");
            if (verdict.fault != FAULT_NONE) {
                m2_in.fault = {true, vector_of(verdict.fault), verdict.fault, access_of(m1.store)};
            } else if (!m1.store && verdict.hit) {
                m2_in.result = extracted(verdict.word, m1.addr, m1.size, m1.sign_extend);
            } else if (m1.store && verdict.cacheable) {
                enters_store_side = true;
            } else {
                needs_access   = true;
                m2_in.pending  = true;
            }
        }
        if (m1.valid && is_sysreg(m1.op_class) && !m1.fault.valid) {
            if (answer.unbuilt) {
                m2_in.fault.valid       = true;
                m2_in.fault.vector      = VEC_ILLEGAL;
                m2_in.fault.status_type = FAULT_NONE;
            } else if (m1.op_class == OPC_RDSYS) {
                m2_in.result = answer.rdata;
            }
        }

        // MEM1's work on the slot in EX's register.
        const bool mem1_leaving = ex.valid && !m1_hold && !flush_q;
        Slot m1_in = ex;
        const bool ex_access = ex.valid && ex.op_class == OPC_MEM;
        if (ex_access) {
            m1_in.byte_en = lanes_of(ex.addr, ex.size);
            if (ex.store) m1_in.wdata = replicated(ex.b, ex.size);
            if (misaligned(ex.addr, ex.size) && !ex.fault.valid)
                m1_in.fault = {true, VEC_ALIGN, FAULT_ALIGN, access_of(ex.store)};
        }
        const bool launch = mem1_leaving && ex_access;
        const bool ask    = mem1_leaving && is_sysreg(ex.op_class) && !ex.fault.valid;
        const bool request   = mem2_leaving && needs_access;
        const bool store_enq = mem2_leaving && enters_store_side;

        if (!rst) {
            diff("launch", dut->o_launch, launch);
            if (launch) {
                diff("launch vaddr", dut->o_launch_vaddr, ex.addr);
                diff("launch store", dut->o_launch_store, ex.store);
            }
            diff("sysreg.valid", dut->o_sysreg_valid, ask);
            if (ask) {
                diff("sysreg.write", dut->o_sysreg_write, ex.op_class == OPC_WRSYS);
                diff("sysreg.dev", dut->o_sysreg_dev, (uint64_t)ex.sysdev);
                diff("sysreg.reg", dut->o_sysreg_reg, (uint64_t)ex.sysreg);
                diff("sysreg.wdata", dut->o_sysreg_wdata, ex.b);
            }
            report("MEM1's requests");
            diff("access request", dut->o_access_req, request);
            if (request) {
                diff("access.cacheable", dut->o_access_cacheable, verdict.cacheable);
                diff("access.addr", dut->o_access_addr, verdict.paddr);
                diff("access.we", dut->o_access_we, m1.store);
                diff("access.byte_en", dut->o_access_byte_en, (uint64_t)m1.byte_en);
                diff("access.wdata", dut->o_access_wdata, m1.wdata);
            }
            report("MEM2's access");
            diff("store enq", dut->o_store_enq, store_enq);
            if (store_enq) {
                diff("store.addr", dut->o_store_addr, verdict.paddr);
                diff("store.byte_en", dut->o_store_byte_en, (uint64_t)m1.byte_en);
                diff("store.wdata", dut->o_store_wdata, m1.wdata);
            }
            report("MEM2's store");
            count(next, hold, flush_q, request, done, done_fault);
            count_stores(store_enq, room_wait && !hold && !flush_q);
        }
        // What the RTL asked of its neighbours, which they answer.
        const bool launched  = rst ? false : (bool)dut->o_launch;
        const bool asked     = rst ? false : (bool)dut->o_sysreg_valid;
        const bool requested = rst ? false : (bool)dut->o_access_req;
        const bool entered   = rst ? false : (bool)dut->o_store_enq;

        tick();

        // The registers take this cycle's decisions.
        if (rst) {
            effects = Effects{};
            m1.valid = m2.valid = false;
            ex = junk_slot();
            verdict_live = answer_live = false;
            done_at = -1;
            full_until = -1;
            cov.resets++;
        } else {
            effects = next;
            if (!hold) {
                m2 = m2_in;
                m2.valid = mem2_leaving;
            } else if (m2.valid && m2.pending && done) {
                m2.pending = false;
                m2.waited  = true;
                if (done_fault)    m2.fault = {true, VEC_BUS_FAULT, FAULT_BUS, access_of(m2.store)};
                else if (!m2.store) m2.result = extracted(done_word, m2.addr, m2.size, m2.sign_extend);
            }
            if (!m1_hold) {
                m1 = m1_in;
                m1.valid = mem1_leaving;
                verdict_live = launched;
                if (launched) verdict = gen_verdict(ex);
                answer_live = asked;
                if (asked) answer = {rnd.next(), rnd.chance(1, 8)};
            }
            if (flush_q) {
                m1.valid = m2.valid = false;
                verdict_live = answer_live = false;
            }
            if (done) done_at = -1;
            if (requested) {
                requested_at = cycle;
                done_at = cycle + gen_latency();
            }
            if (entered) full_until = cycle + gen_write_latency();

            if (flush_q) {
                ex = junk_slot();
            } else if (!m1_hold) {
                ex = next_ex();
            }
        }

        // A flush restarts the front end where WB sent it, and the status
        // changes only with one.
        if (!rst && flush_q) {
            next_pc = landing.to_vector ? (rnd.next() & ~3u) : landing.target;
            if (rnd.chance(1, 2)) supervisor = !supervisor;
            epc = rnd.next() & ~3u;
        }
        if (rst) {
            next_pc = rnd.next() & ~3u;
        }
        cycle++;
    }

    // ── Coverage ──────────────────────────────────────────────────

    void count(const Effects& next, bool hold, bool flush_q, bool request, bool done,
               bool done_fault) {
        if (next.committed) {
            cov.committed[m2.op_class]++;
            if (m2.op_class == OPC_ERET && !m2.fault.valid)  cov.eret++;
            if (m2.op_class == OPC_WRSYS && !m2.fault.valid) cov.wrsys++;
            if (m2.op_class == OPC_RDSYS && !m2.fault.valid) cov.rdsys++;
            if (next.prog_end) cov.prog_end++;
            if (next.fault_record.valid)
                (m2.fault.access == ACC_EXEC ? cov.record_fetch : cov.record_access)++;
            if (next.deferred_taken) {
                cov.deferred_taken++;
                if (!supervisor) cov.deferred_in_user++;
            }
            else if (next.trap)
                cov.trap_unrecorded++;
            if (next.write_en[0] && m2.dst.index == REG_SP)
                (next.write_phys[0] == PHYS_SSP ? cov.write_ssp : cov.write_usp)++;
            if (next.write_en[1]) cov.write_dst2++;
            if (m2.fault.valid && m2.fault.status_type == FAULT_ALIGN) cov.align_fault++;
            if (m2.fault.valid && (m2.fault.status_type == FAULT_TLB_MISS
                                   || m2.fault.status_type == FAULT_PROT)
                && m2.op_class == OPC_MEM)
                cov.translation_fault++;
            if (m2.fault.valid && m2.fault.vector == VEC_ILLEGAL && is_sysreg(m2.op_class))
                cov.sysreg_unbuilt++;
            if (m2.op_class == OPC_MEM && m2.fault.valid && m2.fault.status_type == FAULT_NONE)
                cov.earlier_fault_kept++;
        }
        if (next.flush && m1.valid && m1.op_class == OPC_MEM && !m1.fault.valid
            && verdict.fault == FAULT_NONE && (m1.store || !verdict.hit))
            cov.access_held_behind_trap++;
        if (request) {
            if (m1.store) cov.store_accesses++;
            else          cov.load_accesses++;
            // MEM2 hands on the next access as the waited one commits.
            if (next.committed && m2.waited) cov.back_to_back_access++;
        }
        if (m1.valid && m1.op_class == OPC_MEM && !m1.fault.valid && !m1.store
            && verdict.fault == FAULT_NONE && verdict.hit && !hold && !flush_q)
            cov.load_hits++;
        if (done) {
            const long latency = cycle - requested_at;
            cov.latency[latency <= 2 ? 0 : latency == 3 ? 1 : 2]++;
            if (done_fault) (m2.store ? cov.bus_fault_store : cov.bus_fault_load)++;
        }
        if (hold && ex.valid) cov.ex_held_valid++;
    }

    // room_held: the store in MEM1's register waits for the store buffer,
    // and for nothing else.
    void count_stores(bool store_enq, bool room_held) {
        if (store_enq) {
            cov.store_side++;
            if (cycle == full_until + 1) cov.entered_as_room_came++;
        }
        if (room_held) {
            if (verdict.fault != FAULT_NONE) cov.room_faulted++;
            else if (verdict.cacheable)      cov.room_cacheable++;
            else                             cov.room_uncacheable++;
        }
    }

    void require(const char* what, long count) {
        tests++;
        if (count == 0) {
            errors++;
            printf("  FAIL [coverage]: never %s\n", what);
        }
    }

    void report_coverage() {
        printf("  committed by class:");
        for (int c = 0; c < OP_CLASSES; c++) printf(" %s %ld", CLASS_NAMES[c], cov.committed[c]);
        printf("\n  loads hit %ld; accesses: loads %ld, stores %ld; done after 2 cycles %ld,"
               " 3 %ld, more %ld\n",
               cov.load_hits, cov.load_accesses, cov.store_accesses,
               cov.latency[0], cov.latency[1], cov.latency[2]);
        printf("  faults: bus on a load %ld, on a store %ld; translation %ld; alignment %ld;"
               " an earlier one kept %ld; unbuilt device %ld\n",
               cov.bus_fault_load, cov.bus_fault_store, cov.translation_fault,
               cov.align_fault, cov.earlier_fault_kept, cov.sysreg_unbuilt);
        printf("  an access held behind a trap %ld; back-to-back accesses %ld;"
               " EX held with an op %ld\n",
               cov.access_held_behind_trap, cov.back_to_back_access, cov.ex_held_valid);
        printf("  RDSYS %ld; writes of SSP %ld, USP %ld, dst2 %ld; ERET %ld; WRSYS %ld;"
               " program ends %ld; resets %ld\n",
               cov.rdsys, cov.write_ssp, cov.write_usp, cov.write_dst2, cov.eret, cov.wrsys,
               cov.prog_end, cov.resets);
        printf("  fault records: a fetch's %ld, an access's %ld; traps with none %ld\n",
               cov.record_fetch, cov.record_access, cov.trap_unrecorded);
        printf("  store side: entered %ld, as the buffer had room again %ld; waited for room:"
               " cacheable %ld, uncacheable %ld, faulted %ld\n",
               cov.store_side, cov.entered_as_room_came, cov.room_cacheable,
               cov.room_uncacheable, cov.room_faulted);
        printf("  deferred bus faults taken %ld, in user mode %ld\n",
               cov.deferred_taken, cov.deferred_in_user);

        for (int c = 0; c < OP_CLASSES; c++) {
            char what[64];
            snprintf(what, sizeof(what), "committed a %s op", CLASS_NAMES[c]);
            require(what, cov.committed[c]);
        }
        require("hit a load", cov.load_hits);
        require("sent a load's access", cov.load_accesses);
        require("sent a store's access", cov.store_accesses);
        require("had an access done two cycles after its request", cov.latency[0]);
        require("had an access done three cycles after its request", cov.latency[1]);
        require("had an access done later", cov.latency[2]);
        require("bus-faulted a load", cov.bus_fault_load);
        require("bus-faulted a store", cov.bus_fault_store);
        require("took a translation fault", cov.translation_fault);
        require("took an alignment fault", cov.align_fault);
        require("kept an earlier fault on an access", cov.earlier_fault_kept);
        require("trapped on an unbuilt device", cov.sysreg_unbuilt);
        require("held an access behind a trap", cov.access_held_behind_trap);
        require("sent an access right after a waited one committed", cov.back_to_back_access);
        require("held EX with an op", cov.ex_held_valid);
        require("committed an RDSYS", cov.rdsys);
        require("wrote SSP", cov.write_ssp);
        require("wrote USP", cov.write_usp);
        require("wrote a second destination", cov.write_dst2);
        require("committed an ERET", cov.eret);
        require("committed a WRSYS", cov.wrsys);
        require("ended the program", cov.prog_end);
        require("recorded a fetch's fault", cov.record_fetch);
        require("recorded an access's fault", cov.record_access);
        require("took a trap that records nothing", cov.trap_unrecorded);
        require("put a store on the store side", cov.store_side);
        require("put a store on the store side as the buffer had room again",
                cov.entered_as_room_came);
        require("held a cacheable store for room", cov.room_cacheable);
        require("held an uncacheable store for room", cov.room_uncacheable);
        require("held a store whose translation faulted for room", cov.room_faulted);
        require("took a deferred bus fault", cov.deferred_taken);
        require("took a deferred bus fault in user mode", cov.deferred_in_user);
    }
};

int main(int argc, char** argv) {
    Verilated::commandArgs(argc, argv);
    Bench b;

    // Reset, held two cycles.
    b.run_cycle(true);
    b.run_cycle(true);

    static const int BUBBLE_DENS[] = {64, 4, 2};
    static const int HIT_DENS[]    = {1, 3, 1000};
    static const int LONG_DENS[]   = {1000, 4, 1};
    for (int stretch = 0; stretch < 243; stretch++) {
        b.bubble_den = BUBBLE_DENS[stretch % 3];
        b.hit_den    = HIT_DENS[(stretch / 3) % 3];
        b.long_den   = LONG_DENS[(stretch / 9) % 3];
        for (int c = 0; c < 4096; c++) b.run_cycle(b.rnd.chance(1, 100000));
    }
    b.report_coverage();

    printf("penumbra4_mem_wb: %ld/%ld checks passed\n", tests - errors, tests);
    if (errors) printf("  *** %ld FAILED ***\n", errors);

    b.dut->final();
    delete b.dut;
    return errors ? 1 : 0;
}
