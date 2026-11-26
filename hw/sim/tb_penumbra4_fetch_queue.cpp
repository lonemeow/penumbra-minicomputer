// Verilator testbench for penumbra4_fetch_queue, through
// penumbra4_fetch_queue_test, which builds it one line deep (as the core
// does) and two lines deep.
//
// The queue's contract, from its header:
//   - Up to ENQ_WIDTH entries enter in a cycle: the first i_enq_count of
//     i_entries, in order. The rest of i_entries, and all of it and
//     i_enq_count while i_enq is low, are never read.
//   - The oldest HEAD_WIDTH entries are at o_head, each valid while the queue
//     holds it. An entry enqueued in a cycle reaches the head the next.
//   - ID takes i_deq_count entries from the head.
//   - o_room says ENQ_WIDTH entries fit, from a register: after every edge
//     it is the room the queue's count leaves.
//   - A flush empties the queue whatever else the cycle does, its enqueue
//     and its dequeue included.
//
// A std::deque per queue models it, and every cycle checks the queue's
// outputs against the model's. An entry the queue does not hold is never
// checked: what o_head shows past the valid entries is whatever they last
// held (doc/internals/penumbra4/structure.md, "The stage contract"). The
// directed cases name the corners; a random soak follows, and fails if it
// never reached a corner the queue can reach, so a weak stimulus policy
// shows as a failure rather than as a pass that tested little.
//
// Inputs the contract leaves unread are driven with junk, so a queue that
// read them would show it.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <deque>
#include "Vpenumbra4_fetch_queue_test.h"

// penumbra4_fetch_queue_test's parameters.
static const int ENQ_WIDTH  = 4;    // LINE_WORDS
static const int HEAD_WIDTH = 3;
static const int ENQ_BITS   = 3;    // $clog2(ENQ_WIDTH + 1)
static const int DEQ_BITS   = 2;    // $clog2(HEAD_WIDTH + 1)

static int errors = 0, tests = 0;

static void expect(const char* name, bool cond) {
    tests++;
    if (!cond) { printf("  FAIL [%s]\n", name); errors++; }
}

// xorshift32: deterministic across platforms.
struct Rng {
    uint32_t s = 0x4F51u;
    uint32_t next() { s ^= s << 13; s ^= s >> 17; s ^= s << 5; return s; }
    uint32_t below(uint32_t n) { return next() % n; }
    bool one_in(uint32_t n) { return below(n) == 0; }
};

// One queue's inputs for a cycle.
struct Inputs {
    bool     flush;
    bool     enq;
    int      enq_count;
    uint32_t entries[ENQ_WIDTH];
    int      deq_count;
};

// The corners a soak has to reach. Each is counted where the model applies
// a cycle's inputs.
struct Coverage {
    long enq_and_deq;      // an enqueue and a dequeue in one cycle
    long partial_enq;      // fewer entries than a line
    long wrapped_enq;      // an enqueue crossing the end of the storage
    long full;             // every entry held
    long flush_with_enq;
    long flush_with_deq;
};

struct Queue {
    int                  port;      // the wrapper's index: QUEUE_LINE, QUEUE_DEEP
    const char*          name;
    int                  depth;
    std::deque<uint32_t> model;
    int                  tail;      // where the next entry lands, as the queue's tail pointer
    Coverage             cov;
    bool                 draining   = false;    // the soak's phase
    bool                 exact_fill = false;    // this fill aims at full

    int  size() const { return (int)model.size(); }
    bool room() const { return depth - size() >= ENQ_WIDTH; }
};

// ── Port access: each port packs the two queues' fields, QUEUE_LINE lowest ──
static void set_bit(CData& v, int bit, bool b) {
    v = (CData)((v & ~(1u << bit)) | ((b ? 1u : 0u) << bit));
}
static void set_field(CData& v, int lsb, int bits, unsigned x) {
    unsigned mask = ((1u << bits) - 1u) << lsb;
    v = (CData)((v & ~mask) | ((x << lsb) & mask));
}

static void drive(Vpenumbra4_fetch_queue_test* dut, const Queue& q, const Inputs& in) {
    set_bit(dut->i_flush, q.port, in.flush);
    set_bit(dut->i_enq, q.port, in.enq);
    set_field(dut->i_enq_count, q.port * ENQ_BITS, ENQ_BITS, (unsigned)in.enq_count);
    set_field(dut->i_deq_count, q.port * DEQ_BITS, DEQ_BITS, (unsigned)in.deq_count);
    for (int k = 0; k < ENQ_WIDTH; k++)
        dut->i_entries[q.port * ENQ_WIDTH + k] = in.entries[k];
}

static bool head_valid(const Vpenumbra4_fetch_queue_test* dut, const Queue& q, int k) {
    return (dut->o_head_valid >> (q.port * HEAD_WIDTH + k)) & 1u;
}
static uint32_t head(const Vpenumbra4_fetch_queue_test* dut, const Queue& q, int k) {
    return dut->o_head[q.port * HEAD_WIDTH + k];
}
static bool room(const Vpenumbra4_fetch_queue_test* dut, const Queue& q) {
    return (dut->o_room >> q.port) & 1u;
}

// ── The model ──────────────────────────────────────────────────────────────

// Inputs that do nothing: no flush, no enqueue, no dequeue, and junk in the
// fields the queue must not read while i_enq is low. The junk count may lie
// past ENQ_WIDTH, which the field's width allows: while i_enq is low the
// queue must read neither.
static Inputs idle_inputs(Rng& rnd) {
    Inputs in;
    in.flush     = false;
    in.enq       = false;
    in.enq_count = (int)rnd.below(1u << ENQ_BITS);
    in.deq_count = 0;
    for (int k = 0; k < ENQ_WIDTH; k++)
        in.entries[k] = 0xBAD00000u | (rnd.next() & 0xFFFFFu);
    return in;
}

// Gives the entries an enqueue carries tags no other entry has, so the head
// shows which entry reached it; those past the count keep their junk.
static void tag_entries(Inputs& in, uint32_t& next_tag) {
    if (!in.enq) return;
    for (int k = 0; k < in.enq_count; k++)
        in.entries[k] = next_tag++;
}

// Whether the inputs keep to what the queue's users promise, which its own
// assertions check. A flush cycle promises nothing: the queue empties
// whatever the cycle's enqueue and dequeue are, and checks neither.
static bool keeps_contract(const Queue& q, const Inputs& in) {
    if (in.enq && (in.enq_count < 0 || in.enq_count > ENQ_WIDTH)) return false;
    if (in.deq_count < 0 || in.deq_count > HEAD_WIDTH) return false;
    if (in.flush) return true;
    if (in.enq && !q.room()) return false;
    return in.deq_count <= q.size();
}

static void check_outputs(const Vpenumbra4_fetch_queue_test* dut, const Queue& q,
                          const char* label) {
    char nm[128];
    snprintf(nm, sizeof nm, "%s %s: room with %d held", q.name, label, q.size());
    expect(nm, room(dut, q) == q.room());
    for (int k = 0; k < HEAD_WIDTH; k++) {
        bool held = k < q.size();
        snprintf(nm, sizeof nm, "%s %s: head %d valid with %d held", q.name, label, k,
                 q.size());
        expect(nm, head_valid(dut, q, k) == held);
        if (held && head_valid(dut, q, k)) {
            snprintf(nm, sizeof nm, "%s %s: head %d is 0x%08x, expected 0x%08x",
                     q.name, label, k, head(dut, q, k), q.model[k]);
            expect(nm, head(dut, q, k) == q.model[k]);
        }
    }
}

static void apply(Queue& q, const Inputs& in) {
    int enq_count = in.enq ? in.enq_count : 0;
    if (in.flush) {
        if (enq_count > 0) q.cov.flush_with_enq++;
        if (in.deq_count > 0) q.cov.flush_with_deq++;
        q.model.clear();
        q.tail = 0;
        return;
    }
    if (enq_count > 0 && in.deq_count > 0) q.cov.enq_and_deq++;
    if (enq_count > 0 && enq_count < ENQ_WIDTH) q.cov.partial_enq++;
    if (q.tail + enq_count > q.depth) q.cov.wrapped_enq++;
    for (int k = 0; k < in.deq_count; k++)
        q.model.pop_front();
    for (int k = 0; k < enq_count; k++)
        q.model.push_back(in.entries[k]);
    q.tail = (q.tail + enq_count) % q.depth;
    if (q.size() == q.depth) q.cov.full++;
}

static void tick(Vpenumbra4_fetch_queue_test* dut) {
    dut->i_clk = 0; dut->eval();
    dut->i_clk = 1; dut->eval();
}

// One cycle for every queue: drive each one's inputs, check its outputs
// against the model before the edge (they come from registers, so the
// cycle's own enqueue must not show yet), then clock and apply the inputs to
// the model.
static bool step(Vpenumbra4_fetch_queue_test* dut, Queue* qs, int nq, const Inputs* in,
                 const char* label) {
    for (int i = 0; i < nq; i++) {
        if (!keeps_contract(qs[i], in[i])) {
            printf("  FAIL [%s %s]: inputs outside the queue's contract "
                   "(flush %d, enq %d of %d, deq %d, %d held)\n",
                   qs[i].name, label, in[i].flush, in[i].enq, in[i].enq_count,
                   in[i].deq_count, qs[i].size());
            errors++;
            return false;
        }
        drive(dut, qs[i], in[i]);
    }
    dut->eval();
    for (int i = 0; i < nq; i++)
        check_outputs(dut, qs[i], label);
    tick(dut);
    for (int i = 0; i < nq; i++)
        apply(qs[i], in[i]);
    return true;
}

// ── Directed cases ─────────────────────────────────────────────────────────

// Drives one queue through a cycle while the other idles.
struct Bench {
    Vpenumbra4_fetch_queue_test* dut;
    Queue*   qs;
    int      nq;
    Rng&     rnd;
    uint32_t next_tag;

    Inputs idle() { return idle_inputs(rnd); }

    void cycle(Queue& q, Inputs in, const char* label) {
        Inputs all[2];
        for (int i = 0; i < nq; i++)
            all[i] = (&qs[i] == &q) ? in : idle();
        tag_entries(all[&q - qs], next_tag);
        step(dut, qs, nq, all, label);
    }
    void enq(Queue& q, int count, const char* label) {
        Inputs in = idle();
        in.enq = true;
        in.enq_count = count;
        cycle(q, in, label);
    }
    void deq(Queue& q, int count, const char* label) {
        Inputs in = idle();
        in.deq_count = count;
        cycle(q, in, label);
    }
    void wait(Queue& q, const char* label) { cycle(q, idle(), label); }
    void drain(Queue& q, const char* label) {
        while (q.size() > 0)
            deq(q, q.size() < HEAD_WIDTH ? q.size() : HEAD_WIDTH, label);
    }
};

static void directed(Bench& b, Queue& line, Queue& deep) {
    // Out of reset: empty, with room.
    b.wait(line, "reset");
    expect("reset: line queue has room", room(b.dut, line));
    expect("reset: deep queue has room", room(b.dut, deep));

    // A line enters a cycle before ID sees it, and the room goes with it.
    b.enq(line, ENQ_WIDTH, "line enters");
    b.wait(line, "line at the head");
    expect("line at the head: no room behind a line", !room(b.dut, line));
    b.drain(line, "line drains");

    // A partial line: only the counted entries enter; the rest of i_entries
    // carries junk that must not show.
    b.enq(line, 2, "partial line");
    b.wait(line, "partial line at the head");
    expect("partial line: two valid", head_valid(b.dut, line, 1) && !head_valid(b.dut, line, 2));
    expect("partial line: no room for a line", !room(b.dut, line));

    // Entries leave from the head one at a time, then the queue empties and
    // the room comes back. The tail is two entries in, so the next line
    // wraps the storage.
    b.deq(line, 1, "take one");
    b.deq(line, 1, "take the last");
    b.wait(line, "empty after taking");
    expect("empty after taking: room again", room(b.dut, line));
    b.enq(line, ENQ_WIDTH, "line wraps");
    b.wait(line, "wrapped line at the head");
    b.deq(line, 2, "take two of the wrapped line");
    b.deq(line, 2, "take the rest of the wrapped line");

    // An enqueue of no entries, and junk on the inputs without an enqueue,
    // leave the queue as it is.
    b.enq(line, 0, "enqueue of none");
    b.wait(line, "after the enqueue of none");
    expect("enqueue of none: still empty", !head_valid(b.dut, line, 0));
    b.wait(line, "junk without an enqueue");

    // A flush with an enqueue: the queue is empty afterwards, and the line
    // that follows reads as itself, not as what the flushing cycle wrote.
    b.enq(line, 3, "before the flush");
    {
        Inputs in = b.idle();
        in.flush = true;
        in.enq = true;
        in.enq_count = ENQ_WIDTH;
        b.cycle(line, in, "flush over an enqueue");
    }
    b.wait(line, "after the flush");
    expect("flush over an enqueue: empty", !head_valid(b.dut, line, 0));
    b.enq(line, ENQ_WIDTH, "line after the flush");
    b.wait(line, "line after the flush at the head");

    // A flush with a dequeue, of every entry the head shows.
    {
        Inputs in = b.idle();
        in.flush = true;
        in.deq_count = HEAD_WIDTH;
        b.cycle(line, in, "flush over a dequeue");
    }
    b.wait(line, "after the flush over a dequeue");

    // The deep queue: an enqueue behind entries ID is taking in the same
    // cycle, which the line queue never sees.
    b.enq(deep, ENQ_WIDTH, "deep: first line");
    {
        Inputs in = b.idle();
        in.enq = true;
        in.enq_count = ENQ_WIDTH;
        in.deq_count = 2;
        b.cycle(deep, in, "deep: line in, two out");
    }
    b.wait(deep, "deep: six held");
    expect("deep: no room with six held", !room(b.dut, deep));
    b.deq(deep, 2, "deep: down to four");
    b.wait(deep, "deep: four held");
    expect("deep: room with four held", room(b.dut, deep));
    b.enq(deep, ENQ_WIDTH, "deep: fills");
    b.wait(deep, "deep: full");
    b.drain(deep, "deep: drains");
}

// ── The soak ───────────────────────────────────────────────────────────────

// The soak drives each queue in phases, so that both its edges come round
// every few dozen cycles rather than when the dice allow. A fill enqueues on
// every cycle until a line no longer fits, then a drain dequeues until the
// queue is empty; each phase now and then does the other's work too, so
// enqueues land behind dequeues. Independent choices each cycle would make
// the queue's count a random walk, and full is the far end of it.
//
// Half the fills aim at full. They enqueue no more than keeps a line
// fitting, and then exactly the space left, so the queue ends full: the
// state where its pointers meet as they do when it is empty, told apart only
// by the count. The other fills take any count, partial lines among them,
// which leave the tail off a line's boundary so that later lines wrap the
// storage, and often end with a line not fitting short of full.
//
// The inputs have to keep to the queue's contract (keeps_contract), and the
// soak has to reach every corner in Coverage that the queue's depth allows,
// or the run fails.
static Inputs choose_inputs(Rng& rnd, Queue& q) {
    Inputs in = idle_inputs(rnd);

    if (q.draining && q.size() == 0) {
        q.draining   = false;
        q.exact_fill = rnd.one_in(2);
    } else if (!q.draining && !q.room()) {
        q.draining = true;
    }

    // A flush empties the queue whatever else the cycle does, so its
    // enqueue and dequeue need keep to neither the room nor the count.
    if (rnd.one_in(200)) {
        in.flush     = true;
        in.enq       = rnd.one_in(2);
        in.enq_count = (int)rnd.below(ENQ_WIDTH + 1);
        in.deq_count = (int)rnd.below(HEAD_WIDTH + 1);
        return in;
    }

    int most_deq = std::min(q.size(), HEAD_WIDTH);
    if (!q.draining) {
        // A fill always has room: one without has just become a drain.
        int space = q.depth - q.size();
        in.enq = true;
        if (!q.exact_fill) {
            in.enq_count = (int)rnd.below(ENQ_WIDTH + 1);
        } else if (space <= ENQ_WIDTH) {
            in.enq_count = space;
        } else {
            in.enq_count = 1 + (int)rnd.below(std::min(ENQ_WIDTH, space - ENQ_WIDTH));
        }
        // An exact fill never dequeues: a dequeue beside its last line
        // would leave the queue short of full.
        if (!q.exact_fill && most_deq > 0 && rnd.one_in(8)) {
            in.deq_count = 1 + (int)rnd.below(most_deq);
        }
    } else {
        in.deq_count = (int)rnd.below(most_deq + 1);
        if (q.room() && rnd.one_in(8)) {
            in.enq       = true;
            in.enq_count = (int)rnd.below(ENQ_WIDTH + 1);
        }
    }
    return in;
}

static void soak(Bench& b, long cycles) {
    for (long c = 0; c < cycles && errors == 0; c++) {
        Inputs in[2];
        for (int i = 0; i < b.nq; i++) {
            in[i] = choose_inputs(b.rnd, b.qs[i]);
            tag_entries(in[i], b.next_tag);
        }
        if (!step(b.dut, b.qs, b.nq, in, "soak")) break;
    }
}

static void report_coverage(const Queue& q, bool deep) {
    const Coverage& c = q.cov;
    printf("  %-5s queue: enq+deq %ld, partial %ld, wrapped %ld, full %ld, "
           "flush+enq %ld, flush+deq %ld\n",
           q.name, c.enq_and_deq, c.partial_enq, c.wrapped_enq, c.full,
           c.flush_with_enq, c.flush_with_deq);
    char nm[64];
    auto reached = [&](const char* corner, long n) {
        snprintf(nm, sizeof nm, "%s soak reached: %s", q.name, corner);
        expect(nm, n > 0);
    };
    // A line queue takes a line only when empty, so it never enqueues and
    // dequeues in one cycle; every other corner both queues reach.
    if (deep) reached("an enqueue and a dequeue in one cycle", c.enq_and_deq);
    reached("a partial line", c.partial_enq);
    reached("an enqueue that wraps", c.wrapped_enq);
    reached("a full queue", c.full);
    reached("a flush over an enqueue", c.flush_with_enq);
    reached("a flush over a dequeue", c.flush_with_deq);
}

int main(int argc, char** argv) {
    Verilated::commandArgs(argc, argv);
    Vpenumbra4_fetch_queue_test* dut = new Vpenumbra4_fetch_queue_test;

    Queue qs[2] = {
        { 0, "line", ENQ_WIDTH,     {}, 0, {} },
        { 1, "deep", 2 * ENQ_WIDTH, {}, 0, {} },
    };
    Rng rnd;
    Bench b{ dut, qs, 2, rnd, 0x100u };

    // Drive idle inputs through the reset, so no junk enqueue is pending at
    // its release.
    for (int i = 0; i < 2; i++) {
        Inputs in = idle_inputs(rnd);
        drive(dut, qs[i], in);
    }
    dut->i_rst = 1; tick(dut); tick(dut); dut->i_rst = 0;

    directed(b, qs[0], qs[1]);
    if (errors == 0) {
        for (int i = 0; i < 2; i++)
            qs[i].cov = Coverage{};
        soak(b, 200000);
        if (errors == 0) {
            report_coverage(qs[0], false);
            report_coverage(qs[1], true);
        }
    }

    printf("penumbra4_fetch_queue: %d/%d checks passed\n", tests - errors, tests);
    if (errors) printf("  *** %d FAILED ***\n", errors);

    dut->final();
    delete dut;
    return errors ? 1 : 0;
}
