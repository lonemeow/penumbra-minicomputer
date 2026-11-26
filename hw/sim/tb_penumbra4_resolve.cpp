// Verilator testbench for penumbra4_resolve, through penumbra4_resolve_test.
//
// Resolve's contract, from its header: a taken transfer goes to its target,
// src_a's value for JMP and JALR and the instruction's otherwise, and every
// other op goes to the word after it. Fetch went where the op's prediction
// says, and a direct transfer predicted taken was predicted to its own
// target (prediction_t), so resolve never reads a direct transfer's
// predicted target. A prediction the wrong way mispredicts even when both
// ways lead to the next word. An empty slot mispredicts nothing, and where
// it goes is never read.
//
// The reference model works out where the op goes, compares that with
// where fetch went, and adds the one case the direction counts that the
// addresses do not. Resolve compares no address for a direct transfer, so
// a pass here is what shows it lets through no misprediction the address
// compare would catch. A direct transfer's predicted target is driven
// from the address patterns like any other, so there it is junk too.
//
// The control inputs are swept exhaustively: every class, condition, flag
// state, indirect bit, prediction bit and valid bit. Addresses drawn at
// random would almost never be equal, yet every verdict turns on whether
// two addresses are. So each of the target, src_a's value and the
// predicted target is drawn from a pattern: the fall-through, a value the
// three share, or one of its own. Every combination of patterns runs for
// every control combination, with fresh values each time, and with the PC
// at the last word, whose fall-through wraps to zero, as well as at a
// random one. Every bit of the slot resolve does not read carries fresh
// junk on every evaluation.

#include <cstdint>
#include <cstdio>
#include "Vpenumbra4_resolve_test.h"

// penumbra4_pkg's op_class_e, in its order: only OPC_BRANCH is named here.
static const int OP_CLASSES = 11;
static const int OPC_BRANCH = 2;

static long errors = 0, tests = 0;

// xorshift32: deterministic across platforms.
struct Rng {
    uint32_t s = 0x2E50u;
    uint32_t next() { s ^= s << 13; s ^= s >> 17; s ^= s << 5; return s; }
};

// The fields of a slot resolve reads.
struct Slot {
    bool     valid;
    int      op_class;
    int      cond;
    bool     indirect;
    uint32_t target;
    uint32_t pc;
    bool     pred_taken;
    uint32_t pred_target;
    uint32_t a;
    bool     z, n, c, v;
};

struct Verdict {
    uint32_t next_pc;
    bool     mispredict;
};

// Whether a condition holds for the flags: penumbra_pkg's COND_* in their
// encoding, as cond_eval (with its own exhaustive testbench) decides them.
static bool cond_holds(int cond, bool z, bool n, bool c, bool v) {
    switch (cond) {
        case 0x0: return true;                  // AL
        case 0x1: return z;                     // EQ
        case 0x2: return !z;                    // NE
        case 0x3: return c;                     // CS
        case 0x4: return !c;                    // CC
        case 0x5: return n;                     // MI
        case 0x6: return !n;                    // PL
        case 0x7: return v;                     // VS
        case 0x8: return !v;                    // VC
        case 0x9: return c && !z;               // HI
        case 0xA: return !c || z;               // LS
        case 0xB: return n == v;                // GE
        case 0xC: return n != v;                // LT
        case 0xD: return !z && (n == v);        // GT
        case 0xE: return z || (n != v);         // LE
        default:  return true;                  // BL
    }
}

// Where the op goes, one case of the contract a line.
static uint32_t destination(const Slot& s) {
    uint32_t fall_through = s.pc + 4;
    if (s.op_class != OPC_BRANCH) return fall_through;
    if (s.indirect)               return s.a;
    return cond_holds(s.cond, s.z, s.n, s.c, s.v) ? s.target : fall_through;
}

static bool taken(const Slot& s) {
    return s.op_class == OPC_BRANCH
        && (s.indirect || cond_holds(s.cond, s.z, s.n, s.c, s.v));
}

// Where fetch went: a direct transfer predicted taken went to its own
// target, whatever its predicted target says.
static uint32_t fetched(const Slot& s) {
    if (!s.pred_taken)                            return s.pc + 4;
    if (s.op_class == OPC_BRANCH && !s.indirect)  return s.target;
    return s.pred_target;
}

// Fetch went somewhere else, or went to the right word the wrong way, as
// when both ways lead to the next word.
static Verdict ref_resolve(const Slot& s) {
    uint32_t next_pc  = destination(s);
    bool     elsewhere = next_pc != fetched(s);
    bool     wrong_way = taken(s) != s.pred_taken;
    return {next_pc, s.valid && (elsewhere || wrong_way)};
}

// ── Driving the wrapper ────────────────────────────────────────────────────

static void drive(Vpenumbra4_resolve_test* dut, const Slot& s, Rng& rnd, int slot_bits) {
    const int words = (int)(sizeof(dut->i_junk) / sizeof(dut->i_junk[0]));
    for (int w = 0; w < words; w++) {
        int bits = slot_bits - 32 * w;
        uint32_t mask = bits >= 32 ? 0xFFFFFFFFu : bits <= 0 ? 0u : (1u << bits) - 1u;
        dut->i_junk[w] = rnd.next() & mask;
    }
    dut->i_valid       = s.valid;
    dut->i_op_class    = (CData)s.op_class;
    dut->i_cond        = (CData)s.cond;
    dut->i_indirect    = s.indirect;
    dut->i_target      = s.target;
    dut->i_pc          = s.pc;
    dut->i_pred_taken  = s.pred_taken;
    dut->i_pred_target = s.pred_target;
    dut->i_a           = s.a;
    dut->i_flags       = (CData)((s.v << 3) | (s.c << 2) | (s.z << 1) | (s.n << 0));
    dut->eval();
}

static void report(const char* what, const Slot& s, const Verdict& got, const Verdict& want) {
    if (errors > 10) return;
    printf("  FAIL [%s]: valid %d class %d cond %X indirect %d flags z%d n%d c%d v%d\n"
           "        pc 0x%08x target 0x%08x a 0x%08x predicted %s 0x%08x\n"
           "        got next 0x%08x mispredict %d, expected next 0x%08x mispredict %d\n",
           what, s.valid, s.op_class, s.cond, s.indirect, s.z, s.n, s.c, s.v,
           s.pc, s.target, s.a, s.pred_taken ? "taken to" : "not taken, target",
           s.pred_target, got.next_pc, got.mispredict, want.next_pc, want.mispredict);
}

// ── Address patterns ───────────────────────────────────────────────────────

enum Pattern { FALL_THROUGH, SHARED, OWN, PATTERNS };

static uint32_t address_of(Pattern p, uint32_t fall_through, uint32_t shared, Rng& rnd) {
    switch (p) {
        case FALL_THROUGH: return fall_through;
        case SHARED:       return shared;
        default:           return rnd.next() & ~3u;
    }
}

int main(int argc, char** argv) {
    Verilated::commandArgs(argc, argv);
    Vpenumbra4_resolve_test* dut = new Vpenumbra4_resolve_test;
    Rng rnd;

    dut->eval();
    const int slot_bits = dut->o_slot_bits;

    // Verdicts by whether the op went to its target and whether fetch
    // followed, so the run shows both answers came up for both outcomes.
    long verdicts[2][2] = {{0, 0}, {0, 0}};
    // Mispredictions where fetch was already at the right word.
    long redirects_in_place = 0;

    for (int valid = 0; valid < 2; valid++)
    for (int op_class = 0; op_class < OP_CLASSES; op_class++)
    for (int cond = 0; cond < 16; cond++)
    for (int flags = 0; flags < 16; flags++)
    for (int indirect = 0; indirect < 2; indirect++)
    for (int pred_taken = 0; pred_taken < 2; pred_taken++)
    for (int last_word = 0; last_word < 2; last_word++)
    for (int pt = 0; pt < PATTERNS; pt++)
    for (int pa = 0; pa < PATTERNS; pa++)
    for (int pp = 0; pp < PATTERNS; pp++) {
        Slot s;
        s.valid      = valid;
        s.op_class   = op_class;
        s.cond       = cond;
        s.indirect   = indirect;
        s.pred_taken = pred_taken;
        s.v = (flags >> 3) & 1; s.c = (flags >> 2) & 1;
        s.z = (flags >> 1) & 1; s.n = (flags >> 0) & 1;
        s.pc = last_word ? 0xFFFFFFFCu : (rnd.next() & ~3u);
        uint32_t fall_through = s.pc + 4u;
        uint32_t shared = rnd.next() & ~3u;
        s.target      = address_of((Pattern)pt, fall_through, shared, rnd);
        s.a           = address_of((Pattern)pa, fall_through, shared, rnd);
        s.pred_target = address_of((Pattern)pp, fall_through, shared, rnd);

        drive(dut, s, rnd, slot_bits);
        Verdict want = ref_resolve(s);
        Verdict got  = { dut->o_next_pc, (bool)dut->o_mispredict };

        tests++;
        bool bad = got.mispredict != want.mispredict
                || (s.valid && got.next_pc != want.next_pc);
        if (bad) {
            errors++;
            report("verdict", s, got, want);
        }
        if (s.valid) {
            bool went_to_target = want.next_pc != fall_through;
            verdicts[went_to_target][want.mispredict]++;
            if (want.mispredict && want.next_pc == fetched(s))
                redirects_in_place++;
        }
    }

    printf("  went to the fall-through: %ld followed, %ld mispredicted\n",
           verdicts[0][0], verdicts[0][1]);
    printf("  went elsewhere:           %ld followed, %ld mispredicted\n",
           verdicts[1][0], verdicts[1][1]);
    printf("  redirected in place:      %ld\n", redirects_in_place);
    tests++;
    if (redirects_in_place == 0) {
        errors++;
        printf("  FAIL [coverage]: no prediction the wrong way to the right word\n");
    }
    for (int t = 0; t < 2; t++)
        for (int m = 0; m < 2; m++) {
            tests++;
            if (verdicts[t][m] == 0) {
                errors++;
                printf("  FAIL [coverage]: no op %s that fetch %s\n",
                       t ? "went elsewhere" : "went to the fall-through",
                       m ? "mispredicted" : "followed");
            }
        }

    printf("penumbra4_resolve: %ld/%ld checks passed\n", tests - errors, tests);
    if (errors) printf("  *** %ld FAILED ***\n", errors);

    dut->final();
    delete dut;
    return errors ? 1 : 0;
}
