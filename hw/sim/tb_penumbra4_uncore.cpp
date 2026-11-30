// Verilator testbench for penumbra4_uncore, through penumbra4_uncore_test.
//
// The contract, from the uncore's header and the core-to-uncore port
// (doc/internals/penumbra3/uncore-port.md):
//
// - A requester holds its request until a one-cycle done, and done, fault
//   and line come from registers. A line read is four word reads in
//   address order from the line's address, its fault any of theirs; a word
//   read or a word write is one access, a read's word in word 0.
// - The store buffer holds one store, from its entry until its write
//   completes on the bus: full is high from the cycle after a store enters
//   through the cycle its write completes.
// - Whenever the bus master is idle, the select starts the buffered store's
//   write ahead of both sides' requests, and the data side's ahead of the
//   fetch side's. The bus master is idle except from the cycle after a
//   start through the cycle after its last ack, when its done is up.
// - Every request raised after the cycle a store entered reaches the bus
//   after the store's write has completed.
// - The bus faulting the buffered store's write is a deferred bus fault:
//   held, with the store's address, until WB takes its trap. One the bus
//   reports while one is held is not recorded. WB takes the held one's
//   trap only with the store buffer empty, as ID waits for it to drain,
//   so no write faults in the cycle the hold lets go, and none made
//   before the trap faults inside its handler.
//
// The model runs beside the RTL a cycle at a time, and beside it a check
// of the ordering rule that does not trust the model's select: when a
// request starts on the bus, no store that entered before it was raised is
// still unwritten.
//
// The bench plays every neighbour by its contract and answers what the RTL
// asked for. The requesters raise a request at any time and drop it after
// its done; the store side enters a store whenever full is low; WB takes a
// held fault some cycles after it appears, once the store buffer is empty.
// The device on the bus answers each strobe with a registered ack one or
// more cycles later, from a memory that takes the writes, and faults the
// words of a fault map: in each of four lines of a faulting region, one
// word, a different one in each, so a line read faults at every word in
// turn.

#include <cstdint>
#include <cstdio>
#include <unordered_map>
#include "Vpenumbra4_uncore_test.h"

static long errors = 0, tests = 0;

// xorshift32: deterministic across platforms.
struct Rng {
    uint32_t s = 0x0C0FFEEu;
    uint32_t next() { s ^= s << 13; s ^= s >> 17; s ^= s << 5; return s; }
    int  below(int n)             { return (int)(next() % (uint32_t)n); }
    bool chance(int num, int den) { return below(den) < num; }
};

// ── The address space ──────────────────────────────────────────────────────

static const uint32_t RAM_BASE   = 0x00001000u;   // eight lines that never fault
static const uint32_t FAULT_BASE = 0xF0000000u;   // four lines, one word of each faults
static const int      RAM_LINES = 8, FAULT_LINES = 4;

static bool faults(uint32_t addr) {
    if ((addr & 0xF0000000u) != FAULT_BASE) return false;
    const uint32_t line = (addr >> 4) & 3u, word = (addr >> 2) & 3u;
    return word == line;
}

static uint32_t line_of(uint32_t addr) { return addr & ~0xFu; }

// ── What crosses the port ──────────────────────────────────────────────────

enum Side { FETCH, DATA, STORE };
static const char* const SIDE_NAMES[] = {"fetch", "data", "store"};

struct Req {
    bool     valid;
    bool     cacheable, we;
    uint32_t addr;
    int      byte_en;
    uint32_t wdata;
    long     raised_at;
};

static bool is_line_read(const Req& r) { return r.cacheable && !r.we; }

static const char* kind_of(const Req& r) {
    return is_line_read(r) ? "line read" : r.we ? "word write" : "word read";
}

struct Store {
    bool     valid;
    uint32_t addr;
    int      byte_en;
    uint32_t wdata;
    long     entered_at;
};

static Req word_write_of(const Store& s) {
    return {true, false, true, s.addr, s.byte_en, s.wdata, s.entered_at};
}

// ── The model ──────────────────────────────────────────────────────────────

// The bus master's transaction and its done.
struct BusMaster {
    bool     access;     // a transaction is on the bus
    bool     done;       // its done is up this cycle
    Side     side;
    Req      req;
    int      word;       // the line word the access in flight reads
    uint32_t line[4];
    bool     fault;
    long     began_at;   // the transaction's first cycle on the bus
};

static uint32_t strobe_addr(const BusMaster& bm) {
    return is_line_read(bm.req) ? line_of(bm.req.addr) + 4u * (uint32_t)bm.word : bm.req.addr;
}

struct Deferred {
    bool     valid;
    uint32_t addr;
};

// ── The bench ──────────────────────────────────────────────────────────────

struct Coverage {
    long dones[2][3] = {};             // by side, by kind: line read, word read, word write
    long line_fault_at[4] = {};        // a line read faulted at this word
    long word_read_fault = 0, word_write_fault = 0;
    long store_writes = 0, store_faults = 0;
    long store_ahead_of_data = 0, store_ahead_of_fetch = 0, data_ahead_of_fetch = 0;
    long entered_as_freed = 0;         // a store entered the cycle its entry freed
    long entered_while_busy = 0;       // while the bus master ran another transaction
    long entered_with_data_up = 0;     // while the data side had a request up
    long back_to_back = 0;             // a request raised the cycle after its side's done
    long recorded = 0, dropped = 0, taken = 0;
    long latency[3] = {};              // an ack one, two, or more cycles after its strobe
    long resets = 0;
};

static int kind_index(const Req& r) { return is_line_read(r) ? 0 : r.we ? 2 : 1; }

struct Bench {
    Vpenumbra4_uncore_test* dut = new Vpenumbra4_uncore_test;
    Rng      rnd;
    Coverage cov;
    long     cycle = 0;

    // The requesters and the store side, as the bench drives them.
    Req   fetch{}, data{};
    long  fetch_next = 0, data_next = 0;     // the first cycle a side may raise again
    long  fetch_done_at = -10, data_done_at = -10;

    // The model's registers.
    BusMaster bm{};
    Store     store{};
    Deferred  deferred{};
    bool      taken_before = false;      // WB took the held fault's trap last cycle
    bool      faulted_before = false;    // the buffered store's write faulted last cycle

    // The ordering check: the store whose write has not completed, if any.
    bool  unwritten = false;
    long  unwritten_entered_at = 0;
    long  last_freed_at = -10;               // the cycle a store's entry last freed

    // The device on the bus.
    std::unordered_map<uint32_t, uint32_t> mem;
    bool     dev_in_access = false;
    long     dev_ack_at = 0, dev_began_at = 0;
    uint32_t dev_addr = 0, dev_wdata = 0;
    bool     dev_we = false;
    int      dev_byte_en = 0;

    // A stretch's character.
    int fetch_den = 4, data_den = 4, store_den = 4;   // one cycle in den raises or enters
    int slow_den = 4;                                 // one access in slow_den takes long
    int fault_den = 8;                                // one address in fault_den in the faulting region
    int take_den = 4;                                 // WB takes a held fault one cycle in take_den
    bool stores_fault = false;                        // every store's write faults

    // ── The device ────────────────────────────────────────────────

    uint32_t mem_word(uint32_t addr) {
        auto it = mem.find(addr >> 2);
        if (it != mem.end()) return it->second;
        return (addr >> 2) * 0x9E3779B1u;   // what the device holds before any write
    }

    int gen_latency() {
        if (rnd.below(slow_den) == 0) return 3 + rnd.below(6);
        return 1 + rnd.below(2);
    }

    // ── Stimulus ──────────────────────────────────────────────────

    uint32_t gen_word_addr() {
        if (rnd.below(fault_den) == 0)
            return FAULT_BASE + 16u * (uint32_t)rnd.below(FAULT_LINES) + 4u * (uint32_t)rnd.below(4);
        return RAM_BASE + 16u * (uint32_t)rnd.below(RAM_LINES) + 4u * (uint32_t)rnd.below(4);
    }

    // A store's address: a faulting word's in a stretch where every store
    // faults, so that faults meet one held and one being taken.
    uint32_t gen_store_addr() {
        if (stores_fault) {
            const uint32_t line = (uint32_t)rnd.below(FAULT_LINES);
            return FAULT_BASE + 16u * line + 4u * line;
        }
        return gen_word_addr();
    }

    int gen_byte_en() {
        static const int LANES[] = {0x1, 0x2, 0x4, 0x8, 0x3, 0xC, 0xF, 0xF};
        return LANES[rnd.below(8)];
    }

    Req gen_request(bool writes) {
        Req r{};
        r.valid     = true;
        r.we        = writes && rnd.chance(1, 3);
        r.cacheable = !r.we && rnd.chance(2, 3);
        r.addr      = gen_word_addr() | (r.we ? 0u : (uint32_t)rnd.below(4));
        r.byte_en   = r.we ? gen_byte_en() : rnd.below(16);
        r.wdata     = rnd.next();
        r.raised_at = cycle;
        return r;
    }

    // ── Driving the wrapper ───────────────────────────────────────

    void drive(bool rst, bool enq, const Store& entering, bool taken, bool ack, bool ack_fault,
               uint32_t rdata) {
        dut->i_rst                = rst;
        dut->i_fetch_valid        = fetch.valid;
        dut->i_fetch_cacheable    = fetch.cacheable;
        dut->i_fetch_addr         = fetch.addr;
        dut->i_fetch_byte_en      = (CData)fetch.byte_en;
        dut->i_fetch_wdata        = fetch.wdata;
        dut->i_data_valid         = data.valid;
        dut->i_data_cacheable     = data.cacheable;
        dut->i_data_addr          = data.addr;
        dut->i_data_we            = data.we;
        dut->i_data_byte_en       = (CData)data.byte_en;
        dut->i_data_wdata         = data.wdata;
        dut->i_store_enq          = enq;
        dut->i_store_addr         = entering.addr;
        dut->i_store_byte_en      = (CData)entering.byte_en;
        dut->i_store_wdata        = entering.wdata;
        dut->i_deferred_taken     = taken;
        dut->i_bus_ack            = ack;
        dut->i_bus_fault          = ack ? ack_fault : rnd.chance(1, 2);
        dut->i_bus_rdata          = ack ? rdata : rnd.next();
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

    void describe() {
        if (bm.access || bm.done)
            printf("        bus master: %s's %s at 0x%08x, word %d%s\n", SIDE_NAMES[bm.side],
                   kind_of(bm.req), bm.req.addr, bm.word, bm.done ? ", done" : "");
        else
            printf("        bus master: idle\n");
        if (store.valid)
            printf("        store buffer: 0x%08x lanes 0x%x, entered at %ld\n", store.addr,
                   store.byte_en, store.entered_at);
        if (data.valid)
            printf("        data side: %s at 0x%08x, raised at %ld\n", kind_of(data), data.addr,
                   data.raised_at);
        if (fetch.valid)
            printf("        fetch side: %s at 0x%08x, raised at %ld\n", kind_of(fetch), fetch.addr,
                   fetch.raised_at);
        if (deferred.valid) printf("        deferred bus fault held at 0x%08x\n", deferred.addr);
        if (taken_before)   printf("        WB took the held fault's trap last cycle\n");
        if (faulted_before) printf("        the buffered store's write faulted last cycle\n");
    }

    void report(const char* check) {
        tests++;
        if (!len) return;
        errors++;
        if (errors <= 10) {
            printf("  FAIL cycle %ld [%s]: %s\n", cycle, check, what);
            describe();
        }
        len = 0;
    }

    void check_outputs() {
        diff("store_full", dut->o_store_full, store.valid);
        report("the store buffer");

        diff("deferred.valid", dut->o_deferred_valid, deferred.valid);
        if (deferred.valid) diff("deferred.addr", dut->o_deferred_addr, deferred.addr);
        const bool deferred_differs = len != 0;
        report("the deferred bus fault");
        // Once reported, the RTL's hold is the one the bench goes on with,
        // so one wrong decision on it is reported once.
        if (deferred_differs)
            deferred = {(bool)dut->o_deferred_valid, (uint32_t)dut->o_deferred_addr};

        diff("fetch done", dut->o_fetch_done, bm.done && bm.side == FETCH);
        diff("data done", dut->o_data_done, bm.done && bm.side == DATA);
        if (bm.done && bm.side != STORE) {
            diff("fault", dut->o_fault, bm.fault);
            if (!bm.fault && !bm.req.we) {
                const int words = is_line_read(bm.req) ? 4 : 1;
                for (int w = 0; w < words; w++) {
                    char name[16];
                    snprintf(name, sizeof(name), "line[%d]", w);
                    diff(name, dut->o_line[w], bm.line[w]);
                }
            }
        }
        report("the response");
    }

    // The bus, against the model's transaction. A transaction the RTL
    // started where the model started another, or none, is taken as the
    // RTL's from here, once reported, so one wrong select is reported once.
    void check_bus() {
        const bool re = dut->o_bus_re, we = dut->o_bus_we;
        diff("bus re", re, bm.access && !bm.req.we);
        diff("bus we", we, bm.access && bm.req.we);
        if (bm.access && (re || we)) {
            diff("bus addr", dut->o_bus_addr, strobe_addr(bm));
            diff("bus byte_en", dut->o_bus_byte_en,
                 (uint64_t)(is_line_read(bm.req) ? 0xF : bm.req.byte_en));
            if (bm.req.we) diff("bus wdata", dut->o_bus_wdata, bm.req.wdata);
        }
        const bool mismatch = len != 0;
        report("the bus");
        if (!mismatch) return;

        if (!(re || we)) {
            bm.access = false;
            return;
        }
        struct Candidate { Side side; Req req; };
        Candidate cands[3];
        int n = 0;
        if (store.valid) cands[n++] = {STORE, word_write_of(store)};
        if (data.valid)  cands[n++] = {DATA, data};
        if (fetch.valid) cands[n++] = {FETCH, fetch};
        for (int c = 0; c < n; c++) {
            const Req& r = cands[c].req;
            const uint32_t first = is_line_read(r) ? line_of(r.addr) : r.addr;
            if (r.we == we && first == (uint32_t)dut->o_bus_addr) {
                bm.access   = true;
                bm.side     = cands[c].side;
                bm.req      = r;
                bm.word     = 0;
                bm.fault    = false;
                bm.began_at = cycle;
                return;
            }
        }
    }

    // ── One cycle ─────────────────────────────────────────────────

    void run_cycle(bool rst) {
        // The requesters raise what they will this cycle.
        if (!rst && !fetch.valid && cycle >= fetch_next && rnd.below(fetch_den) == 0) {
            fetch = gen_request(false);
            if (cycle == fetch_done_at + 1) cov.back_to_back++;
        }
        if (!rst && !data.valid && cycle >= data_next && rnd.below(data_den) == 0) {
            data = gen_request(true);
            if (cycle == data_done_at + 1) cov.back_to_back++;
        }
        // The store side enters a store only while full is low.
        dut->eval();
        const bool full = dut->o_store_full;
        const bool enq  = !rst && !full && rnd.below(store_den) == 0;
        Store entering{true, gen_store_addr(), gen_byte_en(), rnd.next(), cycle};
        // WB takes a held fault some cycles after it appears, once the store
        // buffer is empty.
        const bool taken = !rst && dut->o_deferred_valid && dut->o_store_empty
                        && rnd.below(take_den) == 0;

        // The device answers the access in flight.
        const bool     ack       = !rst && dev_in_access && cycle == dev_ack_at;
        const bool     ack_fault = ack && faults(dev_addr);
        const uint32_t rdata     = ack && !dev_we ? mem_word(dev_addr) : rnd.next();

        drive(rst, enq, entering, taken, ack, ack_fault, rdata);

        if (!rst) {
            check_outputs();
            check_bus();
            check_device();
            if (bm.access && bm.began_at == cycle) check_order();
        }

        // ── The model's next state ────────────────────────────────
        const bool idle       = !bm.access && !bm.done;
        const bool store_done = bm.done && bm.side == STORE;
        BusMaster  next       = bm;
        next.done = false;
        if (bm.access) {
            if (ack) {
                next.line[bm.word] = rdata;
                next.fault         = bm.fault || ack_fault;
                if (!is_line_read(bm.req) || bm.word == 3) {
                    next.access = false;
                    next.done   = true;
                } else {
                    next.word = bm.word + 1;
                }
            }
        } else if (idle) {
            Side side = STORE;
            Req  req{};
            bool start = true;
            if (store.valid)      { side = STORE; req = word_write_of(store); }
            else if (data.valid)  { side = DATA;  req = data; }
            else if (fetch.valid) { side = FETCH; req = fetch; }
            else                  start = false;
            if (start && !rst) {
                next.access = true;
                next.side   = side;
                next.req    = req;
                next.word     = 0;
                next.fault    = false;
                next.began_at = cycle + 1;
                count_start(side);
            }
        }

        Store next_store = store;
        if (store_done) next_store.valid = false;
        if (enq) next_store = entering;

        const bool store_faulted = store_done && bm.fault;
        const bool records       = store_faulted && !deferred.valid;
        Deferred   next_deferred = deferred;
        next_deferred.valid = (deferred.valid && !taken) || records;
        if (records) next_deferred.addr = store.addr;

        if (!rst) count(enq, taken, store_done, store_faulted, ack);

        // What the RTL finished, which the requesters drop.
        const bool fetch_done = !rst && dut->o_fetch_done;
        const bool data_done  = !rst && dut->o_data_done;

        // The device takes the access that ends, and a strobe that comes up
        // with none in flight begins the next: a line's next word begins in
        // the cycle after its ack.
        const bool was_in_access = dev_in_access;
        if (ack) {
            if (dev_we && !ack_fault) {
                uint32_t word = mem_word(dev_addr);
                for (int b = 0; b < 4; b++)
                    if ((dev_byte_en >> b) & 1)
                        word = (word & ~(0xFFu << (8 * b))) | (dev_wdata & (0xFFu << (8 * b)));
                mem[dev_addr >> 2] = word;
            }
            dev_in_access = false;
        }
        if (!rst && !was_in_access && (dut->o_bus_re || dut->o_bus_we)) {
            dev_in_access = true;
            dev_began_at  = cycle;
            dev_ack_at    = cycle + gen_latency();
            dev_addr      = dut->o_bus_addr;
            dev_we        = dut->o_bus_we;
            dev_byte_en   = dut->o_bus_byte_en;
            dev_wdata     = dut->o_bus_wdata;
        }

        tick();

        if (rst) {
            bm = BusMaster{};
            store.valid = deferred.valid = false;
            fetch.valid = data.valid = false;
            unwritten = false;
            dev_in_access = false;
            taken_before = faulted_before = false;
            cov.resets++;
        } else {
            bm       = next;
            store    = next_store;
            deferred = next_deferred;
            taken_before   = taken;
            faulted_before = store_faulted;
            if (store_done) {
                unwritten = false;
                last_freed_at = cycle + 1;
            }
            if (enq) {
                unwritten = true;
                unwritten_entered_at = cycle;
            }
            if (fetch_done) {
                fetch.valid   = false;
                fetch_done_at = cycle;
                fetch_next    = cycle + 1 + (rnd.chance(1, 2) ? 0 : rnd.below(8));
            }
            if (data_done) {
                data.valid   = false;
                data_done_at = cycle;
                data_next    = cycle + 1 + (rnd.chance(1, 2) ? 0 : rnd.below(8));
            }
        }
        cycle++;
    }

    // The bus protocol as the device sees it: an access's strobe and fields
    // hold until its ack.
    void check_device() {
        if (!dev_in_access) return;
        diff("strobe held", dut->o_bus_re || dut->o_bus_we, 1);
        diff("addr held", dut->o_bus_addr, dev_addr);
        diff("we held", dut->o_bus_we, dev_we);
        diff("byte_en held", dut->o_bus_byte_en, (uint64_t)dev_byte_en);
        if (dev_we) diff("wdata held", dut->o_bus_wdata, dev_wdata);
        report("the bus protocol");
    }

    // A request the RTL starts on the bus finds no store unwritten that
    // entered before it was raised. The transaction is the RTL's, as the bus
    // check adopts it, so this does not rest on the model's select.
    void check_order() {
        if (bm.side == STORE || !unwritten) return;
        tests++;
        if (unwritten_entered_at < bm.req.raised_at) {
            errors++;
            if (errors <= 10) {
                printf("  FAIL cycle %ld [the order]: the %s side's %s raised at %ld is on the"
                       " bus before the write of the store that entered at %ld\n",
                       cycle, SIDE_NAMES[bm.side], kind_of(bm.req), bm.req.raised_at,
                       unwritten_entered_at);
                describe();
            }
        }
    }

    // ── Coverage ──────────────────────────────────────────────────

    void count_start(Side side) {
        if (side == STORE && data.valid)  cov.store_ahead_of_data++;
        if (side == STORE && fetch.valid) cov.store_ahead_of_fetch++;
        if (side == DATA && fetch.valid)  cov.data_ahead_of_fetch++;
    }

    void count(bool enq, bool taken, bool store_done, bool store_faulted, bool ack) {
        if (bm.done && bm.side != STORE) {
            cov.dones[bm.side][kind_index(bm.req)]++;
            if (bm.fault && is_line_read(bm.req))
                cov.line_fault_at[(line_of(bm.req.addr) >> 4) & 3u]++;
            if (bm.fault && !is_line_read(bm.req))
                (bm.req.we ? cov.word_write_fault : cov.word_read_fault)++;
        }
        if (store_done) {
            cov.store_writes++;
            if (store_faulted) cov.store_faults++;
        }
        if (enq) {
            if (cycle == last_freed_at)        cov.entered_as_freed++;
            if (bm.access || bm.done)          cov.entered_while_busy++;
            if (data.valid)                    cov.entered_with_data_up++;
        }
        if (store_faulted) (deferred.valid ? cov.dropped : cov.recorded)++;
        if (taken) cov.taken++;
        if (ack) {
            const long latency = cycle - dev_began_at;
            cov.latency[latency <= 1 ? 0 : latency == 2 ? 1 : 2]++;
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
        static const char* const KINDS[] = {"line read", "word read", "word write"};
        printf("  dones:");
        for (int s = 0; s < 2; s++)
            for (int k = 0; k < 3; k++)
                if (s == DATA || k < 2)
                    printf(" %s %s %ld;", SIDE_NAMES[s], KINDS[k], cov.dones[s][k]);
        printf("\n  faults: a line read's at word 0 %ld, 1 %ld, 2 %ld, 3 %ld; a word read's %ld,"
               " a word write's %ld\n",
               cov.line_fault_at[0], cov.line_fault_at[1], cov.line_fault_at[2],
               cov.line_fault_at[3], cov.word_read_fault, cov.word_write_fault);
        printf("  stores written %ld, faulted %ld; started ahead of a data request %ld, of a"
               " fetch request %ld; data ahead of fetch %ld\n",
               cov.store_writes, cov.store_faults, cov.store_ahead_of_data,
               cov.store_ahead_of_fetch, cov.data_ahead_of_fetch);
        printf("  stores entered as the entry freed %ld, while the bus was busy %ld, with a data"
               " request up %ld; requests back to back %ld\n",
               cov.entered_as_freed, cov.entered_while_busy, cov.entered_with_data_up,
               cov.back_to_back);
        printf("  deferred bus faults: recorded %ld, dropped while one was held %ld; taken %ld\n",
               cov.recorded, cov.dropped, cov.taken);
        printf("  acks after 1 cycle %ld, 2 %ld, more %ld; resets %ld\n",
               cov.latency[0], cov.latency[1], cov.latency[2], cov.resets);

        for (int s = 0; s < 2; s++)
            for (int k = 0; k < 3; k++) {
                if (s == FETCH && k == 2) continue;
                char what[64];
                snprintf(what, sizeof(what), "finished a %s side %s", SIDE_NAMES[s], KINDS[k]);
                require(what, cov.dones[s][k]);
            }
        for (int w = 0; w < 4; w++) {
            char what[64];
            snprintf(what, sizeof(what), "faulted a line read at word %d", w);
            require(what, cov.line_fault_at[w]);
        }
        require("faulted a word read", cov.word_read_fault);
        require("faulted a word write", cov.word_write_fault);
        require("faulted a store's write", cov.store_faults);
        require("started a store ahead of a data request", cov.store_ahead_of_data);
        require("started a store ahead of a fetch request", cov.store_ahead_of_fetch);
        require("started a data request ahead of a fetch request", cov.data_ahead_of_fetch);
        require("entered a store as the entry freed", cov.entered_as_freed);
        require("entered a store while the bus was busy", cov.entered_while_busy);
        require("entered a store with a data request up", cov.entered_with_data_up);
        require("raised a request right after its side's done", cov.back_to_back);
        require("recorded a deferred bus fault", cov.recorded);
        require("dropped a deferred bus fault while one was held", cov.dropped);
        require("took a deferred bus fault", cov.taken);
        require("had an ack after one cycle", cov.latency[0]);
        require("had an ack after two cycles", cov.latency[1]);
        require("had an ack after more", cov.latency[2]);
    }
};

int main(int argc, char** argv) {
    Verilated::commandArgs(argc, argv);
    Bench b;

    // Reset, held two cycles.
    b.run_cycle(true);
    b.run_cycle(true);

    static const int REQ_DENS[]   = {1, 4, 32};
    static const int STORE_DENS[] = {1, 3, 16};
    static const int SLOW_DENS[]  = {1000, 4, 1};
    static const int FAULT_DENS[] = {2, 8};
    for (int stretch = 0; stretch < 216; stretch++) {
        b.fetch_den = REQ_DENS[stretch % 3];
        b.data_den  = REQ_DENS[(stretch / 3) % 3];
        b.store_den = STORE_DENS[(stretch / 9) % 3];
        b.slow_den  = SLOW_DENS[(stretch / 27) % 3];
        b.fault_den = FAULT_DENS[(stretch / 81) % 2];
        b.take_den  = 1 + (stretch % 5) * 4;
        b.stores_fault = stretch % 7 == 0;
        for (int c = 0; c < 4096; c++) b.run_cycle(b.rnd.chance(1, 100000));
    }
    b.report_coverage();

    printf("penumbra4_uncore: %ld/%ld checks passed\n", tests - errors, tests);
    if (errors) printf("  *** %ld FAILED ***\n", errors);

    b.dut->final();
    delete b.dut;
    return errors ? 1 : 0;
}
