// penumbra4_stage_mem2 — MEM2: takes the access's verdicts and finishes
// the access or hands it on.
//
// An access ends one of four ways as its pair leaves:
//   1. a translation fault, unless MEM1 found a fault first;
//   2. a load the L1-D hit takes its word;
//   3. a cacheable store goes on the store side, into the uncore's store
//      buffer, and is done;
//   4. any other access, a load the L1-D had no word for or an uncacheable
//      store's write, is handed to the L1-D, and the slot says so. WB
//      holds the pair in this stage's register, which it decides from,
//      until the L1-D's word or bus fault enters the slot at its done
//      (doc/internals/penumbra4/structure.md, "A missed load holds its
//      pair at WB").
//
// A store on the store side is done as it leaves. That is safe because
// nothing can stop it from committing:
//   - WB holds this stage in any cycle it decides a flush;
//   - so the store leaves only as the op ahead of it commits without one;
//   - and no older op is left in flight.
//
// A store waits in MEM1's register while the store buffer is full, a
// cacheable one or not: its cacheability is the translation's verdict,
// which comes too late for a hold (doc/internals/penumbra4/structure.md,
// "The stage contract"). An uncacheable store would wait at the uncore
// anyway, as a word access waits for the buffer to drain.
//
// A loaded sub-word is extracted and extended here, from the hit's word or
// the access's.
//
// An RDSYS takes the value its device answered MEM1's request with. A
// sysreg op whose device the machine has not built yet takes the
// illegal-instruction trap: the simulation stops at the request, and a
// board never runs on with a value no device gave.
//
// The output register is the pair WB takes.

module penumbra4_stage_mem2
    import penumbra_pkg::*;
    import penumbra4_pkg::*;
(
    input  logic        i_clk,
    input  logic        i_rst,

    input  pair_t       i_pair,
    input  logic        i_flush,
    input  logic        i_hold,
    output logic        o_hold,

    // ── The verdicts on MEM1's launch ────────────────────────────
    input  paddr_t      i_paddr,
    input  logic        i_cacheable,
    input  fault_type_t i_fault,
    input  logic        i_hit,
    input  word_t       i_word,

    // ── The store side ───────────────────────────────────────────
    output logic        o_store_enq,
    output store_t      o_store,
    input  logic        i_store_full,

    // ── The access the L1-D carries ──────────────────────────────
    output logic        o_access_req,
    output uncore_req_t o_access,
    input  logic        i_access_done,
    input  word_t       i_access_word,
    input  logic        i_access_fault,

    // ── The answer to MEM1's sysreg request ──────────────────────
    input  sysreg_rsp_t i_sysreg,

    output pair_t       o_pair
);

    pair_t pair_q, pair_d;

    function automatic access_t access_of(logic store);
        if (store) begin
            return ACC_WRITE;
        end
        return ACC_READ;
    endfunction

    // ── The verdicts ─────────────────────────────────────────────
    slot_t y;
    slot_t y_out;
    logic  is_access;
    logic  is_sysreg;
    logic  waits_for_room;
    logic  enters_store_side;
    logic  needs_access;
    logic  leaving;
    word_t hit_value;

    assign y         = i_pair.y;
    assign is_access = y.valid && (y.op.op_class == OPC_MEM) && !y.op.fault.valid;
    assign is_sysreg = y.valid && (y.op.op_class inside {OPC_RDSYS, OPC_WRSYS})
                    && !y.op.fault.valid;
    assign waits_for_room = is_access && y.op.store && i_store_full;
    assign leaving   = y.valid && !i_hold && !waits_for_room && !i_flush;

    byte_ext u_extract_hit (
        .i_data     (i_word),
        .i_addr_lo  (y.addr[1:0]),
        .i_size     (y.op.size),
        .i_sign_ext (y.op.sign_extend),
        .o_data     (hit_value)
    );

    always_comb begin
        y_out             = y;
        enters_store_side = 1'b0;
        needs_access      = 1'b0;
        if (is_access) begin
            if (i_fault != FAULT_NONE) begin
                y_out.op.fault.valid       = 1'b1;
                y_out.op.fault.vector      = fault_vec_of(i_fault);
                y_out.op.fault.status_type = i_fault;
                y_out.op.fault.access      = access_of(y.op.store);
            end else if (!y.op.store && i_hit) begin
                y_out.result = hit_value;
            end else if (y.op.store && i_cacheable) begin
                enters_store_side = 1'b1;
            end else begin
                needs_access         = 1'b1;
                y_out.access_pending = 1'b1;
            end
        end
        if (is_sysreg) begin
            if (i_sysreg.unbuilt) begin
                y_out.op.fault.valid       = 1'b1;
                y_out.op.fault.vector      = VEC_ILLEGAL;
                y_out.op.fault.status_type = FAULT_NONE;
            end else if (y.op.op_class == OPC_RDSYS) begin
                y_out.result = i_sysreg.rdata;
            end
        end
    end

    assign o_store_enq        = leaving && enters_store_side;
    assign o_store.addr       = i_paddr;
    assign o_store.byte_en    = y.byte_en;
    assign o_store.wdata      = y.wdata;

    assign o_access_req       = leaving && needs_access;
    assign o_access.cacheable = i_cacheable;
    assign o_access.addr      = i_paddr;
    assign o_access.we        = y.op.store;
    assign o_access.byte_en   = y.byte_en;
    assign o_access.wdata     = y.wdata;

    // ── The access's result, into the waiting slot ───────────────
    slot_t waiting;
    word_t access_value;
    logic  waits_on_access;

    // access_pending is read only with the slot's valid bit. An empty
    // slot's flag is whatever its last op left, so without the valid bit
    // an empty slot could look like one waiting on the L1-D, and the
    // L1-D's done would write its word into it.
    assign waits_on_access = pair_q.y.valid && pair_q.y.access_pending;

    byte_ext u_extract_access (
        .i_data     (i_access_word),
        .i_addr_lo  (pair_q.y.addr[1:0]),
        .i_size     (pair_q.y.op.size),
        .i_sign_ext (pair_q.y.op.sign_extend),
        .o_data     (access_value)
    );

    always_comb begin
        waiting                = pair_q.y;
        waiting.access_pending = 1'b0;
        if (i_access_fault) begin
            waiting.op.fault.valid       = 1'b1;
            waiting.op.fault.vector      = VEC_BUS_FAULT;
            waiting.op.fault.status_type = FAULT_BUS;
            waiting.op.fault.access      = access_of(pair_q.y.op.store);
        end else if (!pair_q.y.op.store) begin
            waiting.result = access_value;
        end
    end

    // The fields load whenever MEM2 is not held, whether or not the slot
    // leaves, and only the valid bits take the leave decision and the
    // flush. That is safe because whatever reads a slot reads its valid
    // bit first, so an empty slot's fields, whatever the stage last
    // loaded, are never used (doc/internals/penumbra4/structure.md, "The
    // stage contract"). Clearing the whole pair when the slot does not
    // leave would put the decision on the reset of every flop here.
    always_comb begin
        pair_d = pair_q;
        if (!i_hold) begin
            pair_d         = i_pair;
            pair_d.y       = y_out;
            pair_d.x.valid = i_pair.x.valid && !waits_for_room;
            pair_d.y.valid = leaving;
        end else if (waits_on_access && i_access_done) begin
            pair_d.y = waiting;
        end
        if (i_flush) begin
            pair_d.x.valid = 1'b0;
            pair_d.y.valid = 1'b0;
        end
    end

    always_ff @(posedge i_clk) begin
        pair_q <= pair_d;
        if (i_rst) begin
            pair_q.x.valid <= 1'b0;
            pair_q.y.valid <= 1'b0;
        end
    end

    assign o_hold = i_hold || waits_for_room;
    assign o_pair = pair_q;

    // ── Contract ─────────────────────────────────────────────────
    // The stage contract (doc/internals/penumbra4/structure.md): a held
    // stage keeps its pair, but for the word or fault its access puts into
    // it, and a flush empties it.
    assert property (@(posedge i_clk) disable iff (i_rst)
        (i_hold && !i_flush && !(waits_on_access && i_access_done)) |=> $stable(pair_q))
        else $fatal(1, "penumbra4_stage_mem2: the pair changed while WB held it");
    assert property (@(posedge i_clk) disable iff (i_rst)
        i_flush |=> !(pair_q.x.valid || pair_q.y.valid))
        else $fatal(1, "penumbra4_stage_mem2: a flush left an op in the register");

    // A waiting pair's access is the L1-D's only one: its done finds the
    // pair here, WB holds the pair until then, and no flush reaches it,
    // since nothing recalls the access and its done would fill a later
    // pair.
    assert property (@(posedge i_clk) disable iff (i_rst)
        i_access_done |-> waits_on_access)
        else $fatal(1, "penumbra4_stage_mem2: the L1-D finished an access no pair waits for");
    assert property (@(posedge i_clk) disable iff (i_rst)
        waits_on_access |-> i_hold)
        else $fatal(1, "penumbra4_stage_mem2: WB took a pair at 0x%08x whose access is not done",
                    pair_q.y.op.pc);
    assert property (@(posedge i_clk) disable iff (i_rst)
        waits_on_access |-> !i_flush)
        else $fatal(1, "penumbra4_stage_mem2: a flush dropped a pair at 0x%08x whose access the L1-D carries",
                    pair_q.y.op.pc);
    assert property (@(posedge i_clk) disable iff (i_rst)
        (o_access_req || o_store_enq) |-> !(i_hold || i_flush))
        else $fatal(1, "penumbra4_stage_mem2: an access from a pair that did not leave");

    // The store side's full is exact: a store enters only while it is low.
    assert property (@(posedge i_clk) disable iff (i_rst)
        o_store_enq |-> !i_store_full)
        else $fatal(1, "penumbra4_stage_mem2: a store at 0x%08x entered a full store buffer",
                    y.op.pc);

endmodule
