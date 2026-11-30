// penumbra4_uncore — serves the L1s' accesses and the cacheable stores from
// the external bus, at the uncore end of the core-to-uncore port
// (doc/internals/penumbra3/uncore-port.md).
//
// The select starts one transaction at a time on the bus master, in this
// order:
//   1. the buffered store's write, so every request made after the store
//      entered reaches the bus after it, as the port promises;
//   2. the data side's request, older than anything the fetch side fetches;
//   3. the fetch side's request.
//
// The store buffer holds one store, from its entry until its write
// completes. Its full is the entry's valid bit: registered and exact.
//
// A buffered store's write that the bus faults is a deferred bus fault
// (doc/system/architecture.md, "Deferred Bus Faults"). The uncore holds
// one, with the write's physical address, until WB says its trap was
// taken; one the bus reports meanwhile is not recorded. The core takes the
// trap only with the buffer empty, so no store made before the trap
// faults inside its handler.

module penumbra4_uncore
    import penumbra_pkg::*;
    import penumbra4_pkg::*;
(
    input  logic        i_clk,
    input  logic        i_rst,

    // ── The fetch side of the core-to-uncore port ────────────────
    input  logic        i_fetch_valid,
    input  uncore_req_t i_fetch_req,
    output logic        o_fetch_done,

    // ── The data side ────────────────────────────────────────────
    input  logic        i_data_valid,
    input  uncore_req_t i_data_req,
    output logic        o_data_done,

    // ── The response both sides share ────────────────────────────
    output logic        o_fault,        // valid with either done
    output line_t       o_line,         // valid with a read's done

    // ── The store side ───────────────────────────────────────────
    input  logic            i_store_enq,
    input  store_t          i_store,
    output logic            o_store_full,
    output logic            o_store_empty,

    // ── The deferred bus fault ───────────────────────────────────
    output deferred_fault_t o_deferred,
    input  logic            i_deferred_taken,   // WB took its trap

    // ── External bus ─────────────────────────────────────────────
    output paddr_t      o_bus_addr,
    output word_t       o_bus_wdata,
    output logic [3:0]  o_bus_byte_en,
    output logic        o_bus_re,
    output logic        o_bus_we,
    input  word_t       i_bus_rdata,
    input  logic        i_bus_ack,
    input  logic        i_bus_fault
);

    typedef enum logic [1:0] {
        SIDE_FETCH,
        SIDE_DATA,
        SIDE_STORE
    } side_e;

    logic        bus_idle;
    logic        bus_done_q;
    logic        bus_fault_q;
    logic        start;
    side_e       side_q, side_d;
    uncore_req_t req;

    // ── The store buffer ─────────────────────────────────────────
    logic   store_valid_q, store_valid_d;
    store_t store_q, store_d;
    logic   store_done;     // the buffered store's write completed

    assign store_done = bus_done_q && (side_q == SIDE_STORE);

    // The entry's fields load in every cycle it is free, whether or not a
    // store enters, and only its valid bit takes the store's entry.
    //
    // That is safe because a store enters only while the entry is free
    // (asserted below):
    //   - the cycle it enters is one in which its fields load;
    //   - they hold from then until its write completes;
    //   - nothing reads them while the valid bit is low.
    //
    // Loading them only on the entry would put the store side's enq, which
    // forms behind MEM2's translation verdict, on the enable of every flop
    // here (doc/internals/penumbra3/uncore-port.md, "Timing").
    //
    // The entry frees with its write, faulted or not.
    always_comb begin
        store_d = store_q;
        if (!store_valid_q) begin
            store_d = i_store;
        end

        store_valid_d = store_valid_q;
        if (store_done) begin
            store_valid_d = 1'b0;
        end
        if (i_store_enq) begin
            store_valid_d = 1'b1;
        end
    end

    always_ff @(posedge i_clk) begin
        if (i_rst) begin
            store_valid_q <= 1'b0;
        end else begin
            store_valid_q <= store_valid_d;
        end
    end

    always_ff @(posedge i_clk) begin
        store_q <= store_d;
    end

    assign o_store_full  = store_valid_q;
    assign o_store_empty = !store_valid_q;

    // ── The select ───────────────────────────────────────────────
    // The buffered store's write goes to the bus master as a word write.
    function automatic uncore_req_t word_write_of(store_t store);
        uncore_req_t write;
        write.cacheable = 1'b0;
        write.addr      = store.addr;
        write.we        = 1'b1;
        write.byte_en   = store.byte_en;
        write.wdata     = store.wdata;
        return write;
    endfunction

    // A buffered store starts whenever the bus master is idle. That is
    // safe because it has not started yet: from its start until the cycle
    // its entry frees, the bus master is never idle.
    always_comb begin
        side_d = side_q;
        req    = i_fetch_req;
        start  = 1'b0;
        if (bus_idle) begin
            if (store_valid_q) begin
                start  = 1'b1;
                side_d = SIDE_STORE;
                req    = word_write_of(store_q);
            end else if (i_data_valid) begin
                start  = 1'b1;
                side_d = SIDE_DATA;
                req    = i_data_req;
            end else if (i_fetch_valid) begin
                start  = 1'b1;
                side_d = SIDE_FETCH;
            end
        end
    end

    always_ff @(posedge i_clk) begin
        if (i_rst) begin
            side_q <= SIDE_FETCH;
        end else begin
            side_q <= side_d;
        end
    end

    // A side's done is the bus master's for the side it serves. Fault and
    // line are the bus master's, and that side owns them in its done cycle.
    assign o_fetch_done = bus_done_q && (side_q == SIDE_FETCH);
    assign o_data_done  = bus_done_q && (side_q == SIDE_DATA);

    penumbra4_bus_master u_bus_master (
        .i_clk         (i_clk),
        .i_rst         (i_rst),
        .i_start       (start),
        .i_req         (req),
        .o_idle        (bus_idle),
        .o_done        (bus_done_q),
        .o_fault       (bus_fault_q),
        .o_line        (o_line),
        .o_bus_addr    (o_bus_addr),
        .o_bus_wdata   (o_bus_wdata),
        .o_bus_byte_en (o_bus_byte_en),
        .o_bus_re      (o_bus_re),
        .o_bus_we      (o_bus_we),
        .i_bus_rdata   (i_bus_rdata),
        .i_bus_ack     (i_bus_ack),
        .i_bus_fault   (i_bus_fault)
    );

    assign o_fault = bus_fault_q;

    // ── The deferred bus fault ───────────────────────────────────
    deferred_fault_t deferred_q, deferred_d;
    logic            store_faulted;     // the buffered store's write faulted

    assign store_faulted = store_done && bus_fault_q;

    always_comb begin
        deferred_d = deferred_q;
        if (i_deferred_taken) begin
            deferred_d.valid = 1'b0;
        end
        if (!deferred_q.valid && store_faulted) begin
            deferred_d = '{valid: 1'b1, addr: store_q.addr};
        end
    end

    always_ff @(posedge i_clk) begin
        // Only need to clear valid bit; address is only read when valid is set
        if (i_rst) deferred_q.valid <= 1'b0;
        else       deferred_q <= deferred_d;
    end

    assign o_deferred = deferred_q;

    // ── Contract ─────────────────────────────────────────────────
    // The port's handshake (doc/internals/penumbra3/uncore-port.md,
    // "Handshake"): a requester holds its request unchanged through its
    // done, a done answers a request up since an earlier cycle and lasts
    // one, and the two sides' dones never coincide.
    assert property (@(posedge i_clk) disable iff (i_rst)
        (i_fetch_valid && !o_fetch_done) |=> (i_fetch_valid && $stable(i_fetch_req)))
        else $error("penumbra4_uncore: the fetch side changed or withdrew its request before its done");
    assert property (@(posedge i_clk) disable iff (i_rst)
        (i_data_valid && !o_data_done) |=> (i_data_valid && $stable(i_data_req)))
        else $error("penumbra4_uncore: the data side changed or withdrew its request before its done");
    assert property (@(posedge i_clk) disable iff (i_rst)
        o_fetch_done |-> (i_fetch_valid && $past(i_fetch_valid)))
        else $error("penumbra4_uncore: a fetch-side done with no request up before it");
    assert property (@(posedge i_clk) disable iff (i_rst)
        o_data_done |-> (i_data_valid && $past(i_data_valid)))
        else $error("penumbra4_uncore: a data-side done with no request up before it");
    assert property (@(posedge i_clk) disable iff (i_rst)
        (o_fetch_done || o_data_done) |=> !(o_fetch_done || o_data_done))
        else $error("penumbra4_uncore: a done longer than a cycle");
    assert property (@(posedge i_clk) disable iff (i_rst)
        !(o_fetch_done && o_data_done))
        else $error("penumbra4_uncore: both sides' dones in one cycle");

    // The store side (doc/internals/penumbra3/uncore-port.md, "The store
    // side"): full is exact, so a store enters only while the entry is
    // free. WB takes only a trap the uncore holds, and only with the store
    // buffer empty, so no write can fault in the cycle the hold lets go.
    assert property (@(posedge i_clk) disable iff (i_rst)
        i_store_enq |-> !store_valid_q)
        else $error("penumbra4_uncore: a store entered a full store buffer");
    assert property (@(posedge i_clk) disable iff (i_rst)
        i_deferred_taken |-> deferred_q.valid)
        else $error("penumbra4_uncore: a deferred bus fault taken with none held");
    assert property (@(posedge i_clk) disable iff (i_rst)
        i_deferred_taken |-> !store_valid_q)
        else $error("penumbra4_uncore: a deferred bus fault taken with a store still buffered");

endmodule
