// Verilator testbench for penumbra4_stage_id, through penumbra4_stage_id_test.
//
// ID's contract, from its header and the stage contract
// (doc/internals/penumbra4/structure.md): one op a cycle, from the queue's
// head into Y, once nothing in flight writes what it reads, a register a
// source names or the flags when it reads them. In flight is every valid
// slot of ID's own register and of the later stages'. A system instruction,
// or an op that does nothing but trap, issues alone into an empty pipeline,
// and nothing issues while one is in flight. A privileged op in user mode
// carries VEC_PRIV, unless it already carries a fault. While a trap
// stands, ID takes no head and issues in its place, under the same rule,
// the trap op that carries it, at the head's PC. The trap is the first of:
// a deferred bus fault the uncore holds, once the store buffer is empty,
// with its vector and type, a write's access, and its address in the
// slot's; the timer's interrupt; the bus devices' interrupt. An interrupt
// stands while SR.I is set, except for the op that issues right after an
// EI with no fault, which is never replaced.
// Otherwise the slot carries the head's op unchanged, the values of src_a
// and src_b (zero for a reference the op does not use, the op's PC for
// R15, else the register file's value of the physical register it names),
// the committed flags, and for RDSPR the SPR's value in a, except USP,
// which is R14's user bank and comes through src_a. A field no stage has
// reached yet is zero. A held ID keeps its register, a flush empties it,
// and X stays empty.
//
// The model runs beside the RTL a cycle at a time and holds what ID's
// register should hold, since the op there is in flight to ID's next
// decision. Every input is drawn afresh each cycle: the head, the slots in
// flight, the status and the register file. Register numbers lean towards
// R13, R14 and R15, whose banking and PC reads are where a compare goes
// wrong, and towards a few others so that a source and a destination meet
// often. The ops in flight come at densities from none to half the slots,
// in stretches, so that both issue and every reason to wait come up. SR.S
// changes only behind a flush, as the status changes it only with a flush
// that empties every stage behind it. A deferred bus fault comes in
// stretches, as the uncore holds one until its trap is taken, and the store
// buffer is empty most cycles. The interrupt lines come in stretches too,
// one, the other or both, as a device holds its request until software
// clears it, and SR.I is drawn each cycle. Every bit ID does not read is
// junk.

#include <cstdint>
#include <cstdio>
#include "Vpenumbra4_stage_id_test.h"

// penumbra4_pkg's op_class_e, in its order.
enum OpClass { OPC_ALU, OPC_MEM, OPC_BRANCH, OPC_FUNIT, OPC_RDSPR, OPC_WRSPR,
               OPC_RDSYS, OPC_WRSYS, OPC_IRQ_MASK, OPC_ERET, OPC_TRAP,
               OP_CLASSES };

static const char* const CLASS_NAMES[OP_CLASSES] = {
    "ALU", "MEM", "BRANCH", "FUNIT", "RDSPR", "WRSPR", "RDSYS", "WRSYS",
    "IRQ_MASK", "ERET", "TRAP"
};

// penumbra_pkg's and penumbra4_pkg's constants the model names.
static const int REG_SP = 14, REG_PC = 15;
static const int PHYS_SSP = 15;
static const int SPR_ESR = 0, SPR_EPC = 1, SPR_USP = 2, SPR_SR = 3, SPR_SCR0 = 4;
static const int SPRS = 8;
static const int VEC_BUS_FAULT = 0, VEC_TIMER = 1, VEC_PRIV = 4, VEC_EXT_IRQ = 9;
static const uint32_t SR_I = 1u << 30;
static const int FAULT_NONE = 0, FAULT_DEFERRED_BUS = 5;
static const int ACC_WRITE = 2;

static const int SLOTS        = 8;    // the later stages': four pairs
static const int OP_WORDS_MAX = 8;

static long errors = 0, tests = 0;

// xorshift32: deterministic across platforms.
struct Rng {
    uint32_t s = 0x1D5EEDu;
    uint32_t next() { s ^= s << 13; s ^= s >> 17; s ^= s << 5; return s; }
    int  below(int n)               { return (int)(next() % (uint32_t)n); }
    bool chance(int num, int den)   { return below(den) < num; }
};

// ── What ID reads ──────────────────────────────────────────────────────────

// A register reference, as reg_ref_t: en says whether the op uses it at
// all. user is not the mode: it marks an R14 that names USP whatever SR.S
// says, as RDSPR USP and WRSPR USP do. phys_of() turns a reference and the
// mode into the physical register it names.
struct Ref {
    bool en, user;
    int  index;
};

struct Fault {
    bool valid;
    int  vector, status_type, access;
};

// What ID reads of an op in flight.
struct Writer {
    bool valid;
    int  op_class;
    Ref  dst, dst2;
    bool writes_flags;
};

// What ID reads of the head's op; the rest of it is junk.
struct Head {
    bool     valid;
    int      op_class;
    Ref      src_a, src_b, dst, dst2;
    bool     reads_flags, writes_flags, privileged;
    bool     irq_enable;   // an IRQ_MASK's: EI, else DI
    int      spr;
    uint32_t pc;
    Fault    fault;
};

// The deferred bus fault the uncore holds, and whether its store buffer
// is empty.
struct Deferred {
    bool     valid;
    uint32_t addr;
    bool     store_empty;
};

// The interrupt lines.
struct Lines {
    bool timer, ext;
};

// The trap that stands in the head's place, if any: what its op carries.
struct Trap {
    bool     pending;
    Fault    fault;
    uint32_t addr;
};

// The status and the register file in a cycle.
struct State {
    bool     supervisor;
    uint32_t sr, epc, esr, scratch[4];
    uint32_t regs[16];   // by physical register
};

// What ID's Y slot holds: the op as ID reads it again, then what the slot
// carries.
struct Issued {
    bool     valid;
    Writer   writer;
    Fault    fault;
    uint32_t a, b;
    int      flags;
    uint32_t addr;
    bool     ei;                   // an EI with no fault, whose delay covers the next op
    uint32_t rest[OP_WORDS_MAX];   // the op's raw bits, its fault cleared
};

// ── The reference model ────────────────────────────────────────────────────

static bool serializes(int op_class) {
    return op_class == OPC_RDSPR || op_class == OPC_WRSPR || op_class == OPC_RDSYS
        || op_class == OPC_WRSYS || op_class == OPC_IRQ_MASK || op_class == OPC_ERET
        || op_class == OPC_TRAP;
}

// The physical register a reference names, or NO_PHYS for R15, the PC,
// which is no register at all: a read of it takes the op's own PC. R14 is
// SSP in supervisor mode unless the reference names USP itself, and USP
// otherwise. The register file numbers SSP 15, the number R15 leaves free
// there, which is why the RTL rules PC reads out ahead of its compares.
static const int NO_PHYS = -1;

static int phys_of(const Ref& r, bool supervisor) {
    if (r.index == REG_PC && !r.user) return NO_PHYS;
    return (r.index == REG_SP && supervisor && !r.user) ? PHYS_SSP : r.index;
}

static bool reads_pc(const Ref& r) {
    return r.en && r.index == REG_PC && !r.user;
}

// Whether the op in flight in w writes the register the source src reads,
// with SR.S as both were issued under.
static bool writes_register(const Writer& w, const Ref& src, bool supervisor) {
    if (!src.en) return false;
    const int read = phys_of(src, supervisor);
    return (w.dst.en && phys_of(w.dst, supervisor) == read) ||
           (w.dst2.en && phys_of(w.dst2, supervisor) == read);
}

static bool writes_source(const Writer& w, const Head& h, bool supervisor) {
    return writes_register(w, h.src_a, supervisor) || writes_register(w, h.src_b, supervisor);
}

static uint32_t operand(const Ref& r, const State& st, uint32_t pc) {
    if (!r.en)       return 0;
    if (reads_pc(r)) return pc;
    return st.regs[phys_of(r, st.supervisor)];
}

static uint32_t spr_value(int spr, const State& st) {
    switch (spr) {
        case SPR_ESR: return st.esr;
        case SPR_EPC: return st.epc;
        case SPR_SR:  return st.sr;
        default:      return st.scratch[spr - SPR_SCR0];   // SCR0 to SCR3
    }
}

// What blocks the op this cycle, each reason on its own. The op is the
// head's, or the trap op in its place.
struct Decision {
    bool issue, takes_head;
    bool no_head, held, serializer_in_flight, behind_an_op;
    bool src_a, src_b, flags;
    bool store_buffer;    // the trap op waits for the store buffer to drain
};

// A trap op, as the decision sees it: the head's presence and PC, and
// nothing read.
static Head trap_head(const Head& h) {
    Head t = h;
    t.op_class    = OPC_TRAP;
    t.src_a.en    = false;
    t.src_b.en    = false;
    t.reads_flags = false;
    return t;
}

static Decision decide(const Head& head, const Deferred& df, const Trap& trap, bool hold,
                       const Writer* flight, int n, const State& st) {
    const Head h = trap.pending ? trap_head(head) : head;
    Decision d{};
    d.no_head = !h.valid;
    d.held    = hold;
    bool anything = false;
    for (int f = 0; f < n; f++) {
        const Writer& w = flight[f];
        if (!w.valid) continue;
        anything = true;
        d.serializer_in_flight |= serializes(w.op_class);
        d.src_a |= writes_register(w, h.src_a, st.supervisor);
        d.src_b |= writes_register(w, h.src_b, st.supervisor);
        d.flags |= h.reads_flags && w.writes_flags;
    }
    d.behind_an_op = serializes(h.op_class) && anything;
    d.store_buffer = df.valid && !df.store_empty;
    d.issue = !d.no_head && !d.held && !d.serializer_in_flight && !d.behind_an_op
           && !d.src_a && !d.src_b && !d.flags && !d.store_buffer;
    d.takes_head = d.issue && !trap.pending;
    return d;
}

// The trap that stands: a deferred bus fault first, whatever SR.I and EI's
// delay say; then, while they let an interrupt in, the timer's ahead of
// the bus devices'.
static Trap trap_of(const Deferred& df, const Lines& irq, const State& st, bool ei_shadow) {
    if (df.valid) return {true, {true, VEC_BUS_FAULT, FAULT_DEFERRED_BUS, ACC_WRITE}, df.addr};
    const bool open = (st.sr & SR_I) && !ei_shadow;
    if (open && irq.timer) return {true, {true, VEC_TIMER, FAULT_NONE, 0}, 0};
    if (open && irq.ext)   return {true, {true, VEC_EXT_IRQ, FAULT_NONE, 0}, 0};
    return {false, {}, 0};
}

static Issued issue_of(const Head& h, const State& st) {
    Issued s{};
    s.valid  = true;
    s.writer = {true, h.op_class, h.dst, h.dst2, h.writes_flags};
    s.fault  = h.fault;
    if (h.privileged && !st.supervisor && !h.fault.valid)
        s.fault = {true, VEC_PRIV, FAULT_NONE, 0};
    s.a = operand(h.src_a, st, h.pc);
    if (h.op_class == OPC_RDSPR && h.spr != SPR_USP) s.a = spr_value(h.spr, st);
    s.b     = operand(h.src_b, st, h.pc);
    s.flags = (int)(st.sr & 0xFu);
    s.ei    = h.op_class == OPC_IRQ_MASK && h.irq_enable && !s.fault.valid;
    return s;
}

// A trap op reads no register, so its operands are zero; its raw bits are
// the wrapper's reference trap op.
static Issued trap_issue(const Trap& trap, const State& st) {
    Issued s{};
    s.valid  = true;
    s.writer = {true, OPC_TRAP, {false, false, 0}, {false, false, 0}, false};
    s.fault  = trap.fault;
    s.flags  = (int)(st.sr & 0xFu);
    s.addr   = trap.addr;
    return s;
}

// ── Describing a cycle for a failure report ────────────────────────────────

// A reference the op does not use shows its junk index in brackets, as
// what a compare that ignored en would have matched.
static const char* ref_text(const Ref& r, char* buf, size_t n) {
    if (!r.en) snprintf(buf, n, "-[R%d]", r.index);
    else       snprintf(buf, n, "R%d%s", r.index, r.user ? "(user)" : "");
    return buf;
}

static void describe_head(const Head& h) {
    char a[24], b[24], d[24], d2[24];
    printf("        head%s: %s src_a %s src_b %s dst %s dst2 %s%s%s%s spr %d pc 0x%08x",
           h.valid ? "" : " (not valid)", CLASS_NAMES[h.op_class],
           ref_text(h.src_a, a, sizeof(a)), ref_text(h.src_b, b, sizeof(b)),
           ref_text(h.dst, d, sizeof(d)), ref_text(h.dst2, d2, sizeof(d2)),
           h.reads_flags ? " reads-flags" : "", h.writes_flags ? " writes-flags" : "",
           h.privileged ? " privileged" : "", h.spr, h.pc);
    if (h.fault.valid) printf(" fault %d", h.fault.vector);
    printf("\n");
}

static void describe_flight(const Writer* flight, int n) {
    for (int f = 0; f < n; f++) {
        const Writer& w = flight[f];
        if (!w.valid) continue;
        char d[24], d2[24];
        printf("        in flight %s: %s dst %s dst2 %s%s\n",
               f == 0 ? "in ID's Y" : "later", CLASS_NAMES[w.op_class],
               ref_text(w.dst, d, sizeof(d)), ref_text(w.dst2, d2, sizeof(d2)),
               w.writes_flags ? " writes-flags" : "");
    }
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
    long issued = 0;
    long waited_alone[8] = {};        // by Decision's reasons, in its order
    long waited_on_own_y = 0;         // on the op in ID's own register alone
    long waited_on_dst2 = 0;          // where only a second destination matched
    long pc_past_ssp_writer = 0;      // R15 read in supervisor mode, SSP written in flight
    long usp_past_ssp_writer = 0;     // USP read in supervisor mode, SSP written in flight
    long ssp_past_usp_writer = 0;     // SSP read, USP written in flight
    long unused_past_writer = 0;      // a source not used, its index written in flight
    long flags_past_writer = 0;       // flags written in flight, the head not reading them
    long priv_faulted = 0, priv_fault_kept = 0, priv_in_supervisor = 0;
    long rdspr[SPRS] = {};
    long held_valid = 0, flushed_held = 0, resets = 0;
    long injected = 0;                // the trap op issued for a deferred bus fault
    long injected_over_faulted = 0;   // in place of a head with a fault of its own
    long injected_over_privileged = 0;// in place of a privileged head in user mode
    long deferred_waited = 0;         // the trap op waited
    long irq_taken[2] = {};           // the trap op issued for the timer's, the devices'
    long irq_timer_over_ext = 0;      // the timer's, with both lines up
    long irq_store_buffered = 0;      // an interrupt's, with the store buffer not empty
    long irq_waited = 0;              // an interrupt's trap op waited
    long deferred_over_irq = 0;       // a deferred bus fault's, with an interrupt let in
    long irq_masked = 0;              // the head issued with a line up and SR.I clear
    long irq_in_ei_delay = 0;         // the head issued with a line up, in EI's delay
};

static const int WAIT_REASONS = 8;
static const char* const WAIT_NAMES[WAIT_REASONS] = {
    "no head", "a hold", "a serializer in flight", "a serializing head behind an op",
    "src_a's writer", "src_b's writer", "the flags' writer", "the store buffer"
};

struct Bench {
    Vpenumbra4_stage_id_test* dut = new Vpenumbra4_stage_id_test;
    Rng      rnd;
    Coverage cov;
    Issued   y{};            // what ID's register should hold
    State    st{};
    long     cycle = 0;
    int      op_words = 0;

    // A stretch's character: how full the later stages are, how often EX
    // holds, and whether the uncore holds a deferred bus fault.
    int  flight_den = 4, hold_den = 8;
    bool deferred_stretch = false;
    int  irq_stretch = 0;    // which lines a stretch raises: none, the timer's, the devices', both
    bool ei_shadow = false;  // the next op to issue is in EI's delay

    Bench() {
        dut->eval();
        const int op_bits = (int)dut->o_head_bits / 3;
        op_words = (op_bits + 31) / 32;
        if (op_words > OP_WORDS_MAX) {
            printf("  op_t is %d bits, wider than the bench allows\n", op_bits);
            errors++;
        }
        st.supervisor = true;
    }

    // ── Stimulus ──────────────────────────────────────────────────

    Ref junk_ref() { return {false, rnd.chance(1, 2), rnd.below(16)}; }

    Ref gen_src() {
        static const int HOT[] = {1, 2, 13, 14, 15};
        if (rnd.chance(1, 4)) return junk_ref();
        int index = rnd.chance(1, 2) ? HOT[rnd.below(5)] : 1 + rnd.below(15);
        return {true, index == REG_SP && rnd.chance(1, 4), index};
    }

    // Decode never names R15 as a destination, nor R0 as one used.
    Ref gen_dst() {
        static const int HOT[] = {1, 2, 13, 14};
        if (rnd.chance(1, 3)) return junk_ref();
        int index = rnd.chance(1, 2) ? HOT[rnd.below(4)] : 1 + rnd.below(14);
        return {true, index == REG_SP && rnd.chance(1, 4), index};
    }

    int gen_class(bool in_flight) {
        // Serializers in flight block everything, so they come rarely there.
        int r = rnd.below(100);
        if (r < (in_flight ? 3 : 30)) {
            static const int SER[] = {OPC_RDSPR, OPC_WRSPR, OPC_RDSYS, OPC_WRSYS,
                                      OPC_IRQ_MASK, OPC_ERET, OPC_TRAP};
            return SER[rnd.below(7)];
        }
        static const int REST[] = {OPC_ALU, OPC_ALU, OPC_ALU, OPC_MEM, OPC_MEM,
                                   OPC_BRANCH, OPC_FUNIT};
        return REST[rnd.below(7)];
    }

    Head gen_head() {
        Head h;
        h.valid        = rnd.chance(7, 8);
        h.op_class     = gen_class(false);
        h.src_a        = gen_src();
        h.src_b        = gen_src();
        h.dst          = gen_dst();
        h.dst2         = rnd.chance(1, 4) ? gen_dst() : junk_ref();
        h.reads_flags  = rnd.chance(1, 4);
        h.writes_flags = rnd.chance(1, 2);
        h.privileged   = rnd.chance(1, 4);
        h.irq_enable   = rnd.chance(1, 2);
        h.spr          = rnd.below(SPRS);   // decode traps any other SPR number
        h.pc           = rnd.next() & ~3u;
        h.fault        = {rnd.chance(1, 8), rnd.below(16), rnd.below(16), rnd.below(8)};
        return h;
    }

    Writer gen_writer() {
        Writer w;
        w.valid        = flight_den > 0 && rnd.below(flight_den) == 0;
        w.op_class     = gen_class(true);
        w.dst          = gen_dst();
        w.dst2         = rnd.chance(1, 4) ? gen_dst() : junk_ref();
        w.writes_flags = rnd.chance(1, 3);
        return w;
    }

    // A deferred bus fault the uncore holds through a stretch, now and then
    // let go of for a cycle, as when its trap is taken and the next comes.
    Deferred gen_deferred() {
        return {deferred_stretch && rnd.chance(15, 16), rnd.next(), rnd.chance(3, 4)};
    }

    // A line a stretch raises is up most cycles, as a device holds its
    // request until software clears it and then may raise another.
    Lines gen_lines() {
        return {(irq_stretch & 1) && rnd.chance(15, 16), (irq_stretch & 2) && rnd.chance(15, 16)};
    }

    void gen_state() {
        st.sr = (st.supervisor ? 1u << 31 : 0u) | (rnd.next() & 0x7FFFFFFFu);
        st.epc = rnd.next();
        st.esr = rnd.next();
        for (int i = 0; i < 4; i++)  st.scratch[i] = rnd.next();
        for (int i = 0; i < 16; i++) st.regs[i] = rnd.next();
    }

    // ── Driving the wrapper ───────────────────────────────────────

    void drive(const Head& h, const Deferred& df, const Lines& irq, const Writer* later,
               bool hold, bool flush, bool rst) {
        fill_junk(dut->i_head_junk, (int)dut->o_head_bits, rnd);
        fill_junk(dut->i_flight_junk, (int)dut->o_flight_bits, rnd);
        dut->i_rst   = rst;
        dut->i_hold  = hold;
        dut->i_flush = flush;

        dut->i_head_valid        = (CData)((rnd.next() & 6u) | (h.valid ? 1u : 0u));
        dut->i_op_class          = (CData)h.op_class;
        dut->i_src_a_en          = h.src_a.en;
        dut->i_src_a_user        = h.src_a.user;
        dut->i_src_a_index       = (CData)h.src_a.index;
        dut->i_src_b_en          = h.src_b.en;
        dut->i_src_b_user        = h.src_b.user;
        dut->i_src_b_index       = (CData)h.src_b.index;
        dut->i_dst_en            = h.dst.en;
        dut->i_dst_user          = h.dst.user;
        dut->i_dst_index         = (CData)h.dst.index;
        dut->i_dst2_en           = h.dst2.en;
        dut->i_dst2_user         = h.dst2.user;
        dut->i_dst2_index        = (CData)h.dst2.index;
        dut->i_reads_flags       = h.reads_flags;
        dut->i_writes_flags      = h.writes_flags;
        dut->i_privileged        = h.privileged;
        dut->i_irq_enable        = h.irq_enable;
        dut->i_spr               = (CData)h.spr;
        dut->i_pc                = h.pc;
        dut->i_fault_valid       = h.fault.valid;
        dut->i_fault_vector      = (CData)h.fault.vector;
        dut->i_fault_status_type = (CData)h.fault.status_type;
        dut->i_fault_access      = (CData)h.fault.access;
        dut->i_deferred_valid    = df.valid;
        dut->i_deferred_addr     = df.addr;
        dut->i_store_empty       = df.store_empty;
        dut->i_irq_timer         = irq.timer;
        dut->i_irq_ext           = irq.ext;

        uint32_t valid = 0, cls = 0, dst_en = 0, dst_user = 0, dst_index = 0;
        uint32_t dst2_en = 0, dst2_user = 0, dst2_index = 0, wflags = 0;
        for (int f = 0; f < SLOTS; f++) {
            const Writer& w = later[f];
            valid      |= (uint32_t)w.valid << f;
            cls        |= (uint32_t)w.op_class << (4 * f);
            dst_en     |= (uint32_t)w.dst.en << f;
            dst_user   |= (uint32_t)w.dst.user << f;
            dst_index  |= (uint32_t)w.dst.index << (4 * f);
            dst2_en    |= (uint32_t)w.dst2.en << f;
            dst2_user  |= (uint32_t)w.dst2.user << f;
            dst2_index |= (uint32_t)w.dst2.index << (4 * f);
            wflags     |= (uint32_t)w.writes_flags << f;
        }
        dut->i_flight_valid        = (CData)valid;
        dut->i_flight_op_class     = cls;
        dut->i_flight_dst_en       = (CData)dst_en;
        dut->i_flight_dst_user     = (CData)dst_user;
        dut->i_flight_dst_index    = dst_index;
        dut->i_flight_dst2_en      = (CData)dst2_en;
        dut->i_flight_dst2_user    = (CData)dst2_user;
        dut->i_flight_dst2_index   = dst2_index;
        dut->i_flight_writes_flags = (CData)wflags;

        dut->i_sr  = st.sr;
        dut->i_epc = st.epc;
        dut->i_esr = st.esr;
        for (int i = 0; i < 4; i++) dut->i_scratch[i] = st.scratch[i];

        // The register file reads combinationally: ID names the registers,
        // then takes their values in the same cycle. X's ports carry junk.
        dut->eval();
        for (int p = 0; p < 4; p++) {
            int phys = (int)((dut->o_read_phys >> (4 * p)) & 0xFu);
            dut->i_read_value[p] = p < 2 ? rnd.next() : st.regs[phys];
        }
        dut->eval();
    }

    void tick() {
        dut->i_clk = 1; dut->eval();
        dut->i_clk = 0; dut->eval();
    }

    // ── Checking ──────────────────────────────────────────────────

    void fail(const char* what, const Head& h, const Writer* flight, bool hold, bool flush) {
        errors++;
        if (errors > 10) return;
        printf("  FAIL cycle %ld: %s (%s mode%s%s)\n", cycle, what,
               st.supervisor ? "supervisor" : "user", hold ? ", held" : "",
               flush ? ", flushed" : "");
        describe_head(h);
        describe_flight(flight, SLOTS + 1);
    }

    void check_register(const Head& h, const Writer* flight, bool hold, bool flush) {
        char what[512];
        int  len = 0;
        auto diff = [&](const char* name, uint64_t got, uint64_t want) {
            if (got == want || len > (int)sizeof(what) - 80) return;
            len += snprintf(what + len, sizeof(what) - len, "%s%s: rtl 0x%llx, model 0x%llx",
                            len ? "; " : "", name, (unsigned long long)got,
                            (unsigned long long)want);
        };
        diff("x.valid", dut->o_x_valid, 0);
        diff("y.valid", dut->o_y_valid, y.valid);
        if (y.valid) {
            diff("y.a", dut->o_y_a, y.a);
            diff("y.b", dut->o_y_b, y.b);
            diff("y.flags", dut->o_y_flags, (uint64_t)y.flags);
            diff("y.fault.valid", dut->o_y_fault_valid, y.fault.valid);
            diff("y.fault.vector", dut->o_y_fault_vector, (uint64_t)y.fault.vector);
            diff("y.fault.status_type", dut->o_y_fault_status_type, (uint64_t)y.fault.status_type);
            diff("y.fault.access", dut->o_y_fault_access, (uint64_t)y.fault.access);
            for (int w = 0; w < op_words; w++) {
                char name[32];
                snprintf(name, sizeof(name), "y.op word %d", w);
                diff(name, dut->o_y_op_rest[w], y.rest[w]);
            }
            diff("y.result", dut->o_y_result, 0);
            diff("y.result2", dut->o_y_result2, 0);
            diff("y.addr", dut->o_y_addr, y.addr);
            diff("y.byte_en", dut->o_y_byte_en, 0);
            diff("y.wdata", dut->o_y_wdata, 0);
            diff("y.access_pending", dut->o_y_access_pending, 0);
        }
        tests++;
        if (len) fail(what, h, flight, hold, flush);
    }

    // ── One cycle ─────────────────────────────────────────────────

    void run_cycle(bool rst) {
        Head   h = gen_head();
        Writer flight[SLOTS + 1];   // ID's own Y, then the later stages' slots
        flight[0] = y.valid ? y.writer : Writer{false, 0, {}, {}, false};
        for (int f = 0; f < SLOTS; f++) flight[1 + f] = gen_writer();
        const bool hold  = hold_den > 0 && rnd.below(hold_den) == 0;
        const bool flush = rnd.chance(1, 32);
        const Deferred df = gen_deferred();
        const Lines    irq = gen_lines();
        gen_state();

        drive(h, df, irq, flight + 1, hold, flush, rst);

        const Trap     trap = trap_of(df, irq, st, ei_shadow);
        const Decision d    = decide(h, df, trap, hold, flight, SLOTS + 1, st);
        Issued next = trap.pending ? trap_issue(trap, st) : issue_of(h, st);
        for (int w = 0; w < op_words; w++)
            next.rest[w] = trap.pending ? dut->o_trap_op_rest[w] : dut->o_head_op_rest[w];

        bool issued = d.issue;
        if (!rst) {
            tests++;
            if ((dut->o_taken != 0) != d.takes_head || dut->o_taken > 1) {
                // From here the model takes the RTL's decision, so that one
                // wrong decision is reported once: kept, it would leave the
                // two disagreeing over what ID's register holds, and every
                // decision behind it would fail on that alone.
                if (!trap.pending) issued = dut->o_taken != 0;
                char what[96];
                snprintf(what, sizeof(what), "taken %d, model %s", (int)dut->o_taken,
                         d.takes_head ? "takes the head" : "does not");
                fail(what, h, flight, hold, flush);
            }
            count(h, df, irq, trap, d, flight, hold, flush);
        }

        tick();

        if (rst) {
            y.valid = false;
            cov.resets++;
        } else if (flush) {
            y.valid = false;
        } else if (!hold) {
            y = next;
            y.valid = issued;
        }
        if (!rst) {
            check_register(h, flight, hold, flush);
            // A trap op's issue shows only in the register, so the model
            // takes the RTL's there, for the same reason as above.
            if (trap.pending && !hold && !flush) y.valid = dut->o_y_valid;
        }

        // EI's delay covers the next op to issue after an EI; an op a flush
        // drops in its issue cycle never issued.
        if (rst)                             ei_shadow = false;
        else if (!hold && !flush && y.valid) ei_shadow = y.ei;

        // SR.S changes only with a flush that empties every stage behind it.
        if ((flush || rst) && rnd.chance(1, 2)) st.supervisor = !st.supervisor;
        cycle++;
    }

    // ── Coverage ──────────────────────────────────────────────────

    void count(const Head& h, const Deferred& df, const Lines& irq, const Trap& trap,
               const Decision& d, const Writer* flight, bool hold, bool flush) {
        const bool reasons[WAIT_REASONS] = {d.no_head, d.held, d.serializer_in_flight,
                                            d.behind_an_op, d.src_a, d.src_b, d.flags,
                                            d.store_buffer};
        int n = 0, which = 0;
        for (int r = 0; r < WAIT_REASONS; r++) if (reasons[r]) { n++; which = r; }
        if (n == 1) cov.waited_alone[which]++;

        const bool line_up = irq.timer || irq.ext;
        const bool irq_open = (st.sr & SR_I) && !ei_shadow;
        if (trap.pending) {
            if (!d.issue) {
                if (df.valid) cov.deferred_waited++;
                else          cov.irq_waited++;
                return;
            }
            if (df.valid) {
                cov.injected++;
                if (irq_open && line_up) cov.deferred_over_irq++;
                if (h.fault.valid) cov.injected_over_faulted++;
                if (h.privileged && !st.supervisor && !h.fault.valid)
                    cov.injected_over_privileged++;
            } else {
                cov.irq_taken[trap.fault.vector == VEC_TIMER ? 0 : 1]++;
                if (irq.timer && irq.ext) cov.irq_timer_over_ext++;
                if (!df.store_empty)      cov.irq_store_buffered++;
            }
            return;
        }
        if (d.issue && line_up) {
            if (!(st.sr & SR_I)) cov.irq_masked++;
            else if (ei_shadow)  cov.irq_in_ei_delay++;
        }

        if (hold && y.valid) {
            cov.held_valid++;
            if (flush) cov.flushed_held++;
        }
        if (!d.issue) {
            // A source wait that only ID's own Y explains, or only a dst2.
            if (n == 1 && (d.src_a || d.src_b)) {
                bool later = false, by_dst = false;
                for (int f = 0; f < SLOTS + 1; f++) {
                    if (!flight[f].valid) continue;
                    if (f > 0) later |= writes_source(flight[f], h, st.supervisor);
                    Writer dst_only = flight[f];
                    dst_only.dst2.en = false;
                    by_dst |= writes_source(dst_only, h, st.supervisor);
                }
                if (!later) cov.waited_on_own_y++;
                if (!by_dst) cov.waited_on_dst2++;
            }
            return;
        }

        cov.issued++;
        bool ssp_writer = false, usp_writer = false, flags_writer = false;
        int  written[16] = {};
        for (int f = 0; f < SLOTS + 1; f++) {
            const Writer& w = flight[f];
            if (!w.valid) continue;
            const Ref* dsts[2] = {&w.dst, &w.dst2};
            for (const Ref* r : dsts) {
                if (!r->en) continue;
                written[r->index] = 1;
                if (r->index == REG_SP) {
                    if (phys_of(*r, st.supervisor) == PHYS_SSP) ssp_writer = true;
                    else                                        usp_writer = true;
                }
            }
            flags_writer |= w.writes_flags;
        }
        const Ref* srcs[2] = {&h.src_a, &h.src_b};
        for (const Ref* r : srcs) {
            if (st.supervisor && reads_pc(*r) && ssp_writer)                 cov.pc_past_ssp_writer++;
            if (st.supervisor && r->en && r->index == REG_SP && r->user && ssp_writer)
                cov.usp_past_ssp_writer++;
            if (st.supervisor && r->en && r->index == REG_SP && !r->user && usp_writer)
                cov.ssp_past_usp_writer++;
            if (!r->en && written[r->index])                                 cov.unused_past_writer++;
        }
        if (!h.reads_flags && flags_writer) cov.flags_past_writer++;

        if (h.privileged && !st.supervisor) {
            if (h.fault.valid) cov.priv_fault_kept++;
            else               cov.priv_faulted++;
        }
        if (h.privileged && st.supervisor) cov.priv_in_supervisor++;
        if (h.op_class == OPC_RDSPR) cov.rdspr[h.spr]++;
    }

    void require(const char* what, long count) {
        tests++;
        if (count == 0) {
            errors++;
            printf("  FAIL [coverage]: never %s\n", what);
        }
    }

    void report_coverage() {
        printf("  issued %ld; waited on one reason alone:", cov.issued);
        for (int r = 0; r < WAIT_REASONS; r++)
            printf(" %s %ld%s", WAIT_NAMES[r], cov.waited_alone[r],
                   r < WAIT_REASONS - 1 ? "," : "\n");
        printf("  waited on ID's own Y alone %ld, on a dst2 alone %ld\n",
               cov.waited_on_own_y, cov.waited_on_dst2);
        printf("  issued past: an SSP writer reading R15 %ld, reading USP %ld; a USP writer"
               " reading SSP %ld; a writer of an unused source's index %ld; a flag writer %ld\n",
               cov.pc_past_ssp_writer, cov.usp_past_ssp_writer, cov.ssp_past_usp_writer,
               cov.unused_past_writer, cov.flags_past_writer);
        printf("  privileged: faulted %ld, earlier fault kept %ld, in supervisor mode %ld;"
               " held a valid op %ld, flushed it %ld; resets %ld\n",
               cov.priv_faulted, cov.priv_fault_kept, cov.priv_in_supervisor,
               cov.held_valid, cov.flushed_held, cov.resets);
        printf("  deferred bus faults: trap op issued %ld, in place of a head with a fault"
               " %ld, of a privileged head in user mode %ld; waited %ld\n",
               cov.injected, cov.injected_over_faulted, cov.injected_over_privileged,
               cov.deferred_waited);
        printf("  interrupts: trap op issued for the timer %ld, the devices %ld, the timer"
               " over both %ld, with stores buffered %ld; waited %ld; a deferred bus fault"
               " ahead %ld; head issued masked %ld, in EI's delay %ld\n",
               cov.irq_taken[0], cov.irq_taken[1], cov.irq_timer_over_ext,
               cov.irq_store_buffered, cov.irq_waited, cov.deferred_over_irq, cov.irq_masked,
               cov.irq_in_ei_delay);

        require("issued", cov.issued);
        for (int r = 0; r < WAIT_REASONS; r++) {
            char what[96];
            snprintf(what, sizeof(what), "waited on %s alone", WAIT_NAMES[r]);
            require(what, cov.waited_alone[r]);
        }
        require("waited on ID's own Y alone", cov.waited_on_own_y);
        require("waited on a dst2 alone", cov.waited_on_dst2);
        require("issued a read of R15 past an SSP writer", cov.pc_past_ssp_writer);
        require("issued a read of USP past an SSP writer", cov.usp_past_ssp_writer);
        require("issued a read of SSP past a USP writer", cov.ssp_past_usp_writer);
        require("issued past a writer of an unused source's index", cov.unused_past_writer);
        require("issued past a flag writer", cov.flags_past_writer);
        require("faulted a privileged op in user mode", cov.priv_faulted);
        require("kept an earlier fault on a privileged op", cov.priv_fault_kept);
        require("issued a privileged op in supervisor mode", cov.priv_in_supervisor);
        for (int s = 0; s < SPRS; s++) {
            char what[64];
            snprintf(what, sizeof(what), "issued RDSPR of SPR %d", s);
            require(what, cov.rdspr[s]);
        }
        require("held a valid op", cov.held_valid);
        require("flushed a held op", cov.flushed_held);
        require("issued a deferred bus fault's trap op", cov.injected);
        require("issued it in place of a head with a fault of its own",
                cov.injected_over_faulted);
        require("issued it in place of a privileged head in user mode",
                cov.injected_over_privileged);
        require("held a deferred bus fault's trap op back", cov.deferred_waited);
        require("issued the timer's interrupt", cov.irq_taken[0]);
        require("issued the bus devices' interrupt", cov.irq_taken[1]);
        require("issued the timer's interrupt with both lines up", cov.irq_timer_over_ext);
        require("issued an interrupt with the store buffer not empty", cov.irq_store_buffered);
        require("held an interrupt's trap op back", cov.irq_waited);
        require("issued a deferred bus fault ahead of an interrupt", cov.deferred_over_irq);
        require("issued the head with a line up and SR.I clear", cov.irq_masked);
        require("issued the head with a line up in EI's delay", cov.irq_in_ei_delay);
    }
};

int main(int argc, char** argv) {
    Verilated::commandArgs(argc, argv);
    Bench b;

    // Reset, held two cycles.
    b.run_cycle(true);
    b.run_cycle(true);

    static const int FLIGHT_DENS[] = {0, 16, 4, 2};   // 0: nothing in flight
    static const int HOLD_DENS[]   = {0, 8, 2};       // 0: never held
    for (int stretch = 0; stretch < 512; stretch++) {
        b.flight_den       = FLIGHT_DENS[stretch % 4];
        b.hold_den         = HOLD_DENS[(stretch / 4) % 3];
        b.deferred_stretch = (stretch / 12) % 4 == 3;
        b.irq_stretch      = (stretch / 48) % 4;
        for (int c = 0; c < 2048; c++) b.run_cycle(b.rnd.chance(1, 50000));
    }
    b.report_coverage();

    printf("penumbra4_stage_id: %ld/%ld checks passed\n", tests - errors, tests);
    if (errors) printf("  *** %ld FAILED ***\n", errors);

    b.dut->final();
    delete b.dut;
    return errors ? 1 : 0;
}
