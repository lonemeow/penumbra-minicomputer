// penumbra4_stage_id — ID: decides which ops issue and in which slots,
// and reads their registers.
//
// One op a cycle, from the queue's head into Y. An op issues once nothing
// in flight writes what it reads, since no result is forwarded: every value
// comes from the register file and the committed status. A system
// instruction issues alone into an empty pipeline, and nothing issues
// behind it until it has committed; so does an op that does nothing but
// trap, as nothing behind it would commit. A privileged op in user mode
// issues carrying VEC_PRIV.
//
// In the head's place, ID issues a trap op of its own, and the head stays
// in the queue: the trap op has the head's PC, so the head runs after
// ERET. Of the traps standing, it takes the first of:
//   1. a deferred bus fault the uncore holds, with the faulted write's
//      physical address in the slot's address, for the MMU's fault
//      registers; it is not maskable (doc/system/architecture.md,
//      "Deferred Bus Faults");
//   2. the timer's interrupt;
//   3. the bus devices' interrupt.
// An interrupt stands while SR.I is set, except in EI's delay: the op that
// issues right after an EI is never replaced (doc/system/architecture.md,
// "EI — Enable Interrupts").
//
// While a trap stands, the head does not issue, and the trap op waits for:
//   - a head, so that it has a PC;
//   - the empty pipeline its class asks for;
//   - for a deferred bus fault, the store buffer to drain.
//
// The drain keeps the handler, which reports the deferred bus fault, from
// taking another for a store made before the trap:
//   - once the buffer is empty, every store that entered before the trap
//     has had its write answered;
//   - a fault among them came while this one was held, so it was not
//     recorded;
//   - no store enters behind the trap op, which serializes.
//
// The ops in flight are read from the stage registers: this stage's own,
// and the later ones the core hands in, the pair WB commits last.
// Operands are captured here: a source of R15 takes the op's PC, RDSPR
// takes its register's value, and the flags are the committed ones.
//
// The output register is the pair EX works on.

module penumbra4_stage_id
    import penumbra_pkg::*;
    import penumbra4_pkg::*;
#(
    parameter int HEAD_WIDTH = 3,
    parameter int LATER      = 4     // stage registers after this one
)(
    input  logic                              i_clk,
    input  logic                              i_rst,

    input  op_t    [HEAD_WIDTH-1:0]           i_head,
    input  logic   [HEAD_WIDTH-1:0]           i_head_valid,
    output logic   [$clog2(HEAD_WIDTH+1)-1:0] o_taken,

    input  logic                              i_flush,
    input  logic                              i_hold,
    input  pair_t  [LATER-1:0]                i_in_flight,

    input  deferred_fault_t                   i_deferred,
    input  logic                              i_store_empty,
    input  logic                              i_irq_timer,     // registered at the machine
    input  logic                              i_irq_ext,

    input  sr_t                               i_sr,
    input  word_t                             i_epc,
    input  word_t                             i_esr,
    input  word_t  [3:0]                      i_scratch,

    output phys_reg_t [3:0]                   o_read_phys,
    input  word_t     [3:0]                   i_read_value,

    output pair_t                             o_pair
);

    localparam int READ_PORT_Y_A = 2;
    localparam int READ_PORT_Y_B = 3;
    localparam int FLIGHT        = 2 * (LATER + 1);

    pair_t pair_q, pair_d;

    function automatic logic serializes(op_class_e op_class);
        return op_class inside {OPC_RDSPR, OPC_WRSPR, OPC_RDSYS, OPC_WRSYS,
                                OPC_IRQ_MASK, OPC_ERET, OPC_TRAP};
    endfunction

    // ── The ops in flight ────────────────────────────────────────
    slot_t [FLIGHT-1:0] flight;
    logic               anything_in_flight;
    logic               serializer_in_flight;

    always_comb begin
        flight[0] = pair_q.x;
        flight[1] = pair_q.y;
        for (int s = 0; s < LATER; s++) begin
            flight[2 + 2 * s]     = i_in_flight[s].x;
            flight[2 + 2 * s + 1] = i_in_flight[s].y;
        end
        anything_in_flight   = 1'b0;
        serializer_in_flight = 1'b0;
        for (int f = 0; f < FLIGHT; f++) begin
            anything_in_flight   |= flight[f].valid;
            serializer_in_flight |= flight[f].valid && serializes(flight[f].op.op_class);
        end
    end

    // ── The head ─────────────────────────────────────────────────
    op_t  op;
    logic source_hazard;
    logic takes_head;   // the head issues
    logic injects;      // a trap op issues in its place
    logic issue;

    always_comb begin
        op = i_head[0];
        if (op.privileged && !i_sr.s && !op.fault.valid) begin
            op.fault             = '0;
            op.fault.valid       = 1'b1;
            op.fault.vector      = VEC_PRIV;
            op.fault.status_type = FAULT_NONE;
        end
    end

    // A source of R15 reads the op's own PC, not the register file.
    function automatic logic reads_pc(reg_ref_t src);
        return src.en && src.index == REG_PC && !src.user;
    endfunction

    // Whether an op writes what a source reads. A source that reads the PC
    // reads no physical register, and no op writes the PC; it is ruled out
    // ahead of the compare, where its number would match SSP's.
    // A slot carries more than its destinations.
    /* verilator lint_off UNUSEDSIGNAL */
    function automatic logic writes_source(slot_t s, reg_ref_t src, logic supervisor);
        phys_reg_t read;
        if (!src.en || reads_pc(src)) begin
            return 1'b0;
        end
        read = phys_reg_of(src, supervisor);
        return (s.op.dst.en  && phys_reg_of(s.op.dst,  supervisor) == read)
            || (s.op.dst2.en && phys_reg_of(s.op.dst2, supervisor) == read);
    endfunction
    /* verilator lint_on UNUSEDSIGNAL */

    // The head waits while an op in flight writes a register it reads, or
    // the flags when it reads them.
    always_comb begin
        source_hazard = 1'b0;
        for (int f = 0; f < FLIGHT; f++) begin
            if (flight[f].valid) begin
                source_hazard |= writes_source(flight[f], op.src_a, i_sr.s)
                              || writes_source(flight[f], op.src_b, i_sr.s)
                              || (op.reads_flags && flight[f].op.writes_flags);
            end
        end
    end

    // ── The trap op ──────────────────────────────────────────────
    function automatic fault_t deferred_bus_fault();
        fault_t fault;
        fault.valid       = 1'b1;
        fault.vector      = VEC_BUS_FAULT;
        fault.status_type = FAULT_DEFERRED_BUS;
        fault.access      = ACC_WRITE;
        return fault;
    endfunction

    function automatic fault_t interrupt(vector_t vector);
        fault_t fault;
        fault             = '0;
        fault.valid       = 1'b1;
        fault.vector      = vector;
        fault.status_type = FAULT_NONE;
        return fault;
    endfunction

    logic   ei_shadow_q, ei_shadow_d;   // the next op to issue is in EI's delay
    logic   trap_pending;               // a trap stands in the head's place
    fault_t trap_fault;                 // which one

    always_comb begin
        trap_pending = 1'b0;
        trap_fault   = '0;
        if (i_deferred.valid) begin
            trap_pending = 1'b1;
            trap_fault   = deferred_bus_fault();
        end else if (i_sr.i && !ei_shadow_q) begin
            if (i_irq_timer) begin
                trap_pending = 1'b1;
                trap_fault   = interrupt(VEC_TIMER);
            end else if (i_irq_ext) begin
                trap_pending = 1'b1;
                trap_fault   = interrupt(VEC_EXT_IRQ);
            end
        end
    end

    // Its prediction is that fetch went on to the word after it, which is
    // where an op that is not a transfer goes, so EX finds no misprediction
    // in it.
    op_t trap;
    op_t issued;        // the op the slot carries: the head's, or the trap op

    always_comb begin
        trap   = trap_op(trap_fault, i_head[0].pc, '0);
        issued = op;
        if (trap_pending) begin
            issued = trap;
        end
    end

    // EI's delay: the shadow is set as an EI issues and cleared as the next
    // op does, so it covers that op. That is safe because:
    //   - an EI serializes, so the next op issues only once the EI has
    //     committed, and SR.I, read as committed, is set by then;
    //   - a trap op waits for an empty pipeline, so none issues until the
    //     op after the EI has left it.
    // An op a flush drops in its issue cycle never issued, and an EI that
    // carries a fault never commits, so neither moves the shadow.
    always_comb begin
        ei_shadow_d = ei_shadow_q;
        if (issue && !i_flush) begin
            ei_shadow_d = (issued.op_class == OPC_IRQ_MASK) && issued.irq_enable
                       && !issued.fault.valid;
        end
    end

    always_ff @(posedge i_clk) begin
        if (i_rst) begin
            ei_shadow_q <= 1'b0;
        end else begin
            ei_shadow_q <= ei_shadow_d;
        end
    end

    // The flush is not a term of the issue decision. That is safe because
    // both of the decision's receivers apply the flush themselves: ID's
    // valid bit is cleared after the decision, and the queue empties on
    // the flush whatever ID takes. Folding the flush in would carry EX's
    // misprediction through the decision into the queue's count and room
    // in the same cycle, which the timing classes rule out
    // (doc/internals/penumbra4/structure.md, "Timing classes").
    assign takes_head = i_head_valid[0] && !i_hold
                     && !serializer_in_flight
                     && !(serializes(op.op_class) && anything_in_flight)
                     && !source_hazard
                     && !trap_pending;
    assign injects    = trap_pending && i_head_valid[0] && !i_hold && !anything_in_flight
                     && (!i_deferred.valid || i_store_empty);
    assign issue      = takes_head || injects;

    // ── Operands ─────────────────────────────────────────────────
    function automatic word_t spr_value(spr_index_t spr);
        case (spr)
            SPR_ESR:  return i_esr;
            SPR_EPC:  return i_epc;
            SPR_SR:   return word_t'(i_sr);
            SPR_SCR0: return i_scratch[0];
            SPR_SCR1: return i_scratch[1];
            SPR_SCR2: return i_scratch[2];
            SPR_SCR3: return i_scratch[3];
            default:  return '0;
        endcase
    endfunction

    function automatic word_t operand(reg_ref_t ref_, word_t file_value, vaddr_t pc);
        if (!ref_.en) begin
            return '0;
        end else if (reads_pc(ref_)) begin
            return word_t'(pc);
        end
        return file_value;
    endfunction

    always_comb begin
        o_read_phys                = '0;
        o_read_phys[READ_PORT_Y_A] = phys_reg_of(op.src_a, i_sr.s);
        o_read_phys[READ_PORT_Y_B] = phys_reg_of(op.src_b, i_sr.s);
    end

    slot_t slot;

    always_comb begin
        slot       = '0;
        slot.valid = 1'b1;
        slot.op    = issued;
        slot.a     = operand(issued.src_a, i_read_value[READ_PORT_Y_A], issued.pc);
        slot.b     = operand(issued.src_b, i_read_value[READ_PORT_Y_B], issued.pc);
        if (issued.op_class == OPC_RDSPR && issued.spr != SPR_USP) begin
            slot.a = spr_value(issued.spr);
        end
        slot.flags = i_sr.flags;
        if (i_deferred.valid) begin
            slot.addr = vaddr_t'(i_deferred.addr);
        end
    end

    // The slot loads whenever ID is not held, whether or not the head
    // issues, and only the valid bit takes the issue decision and the
    // flush. That is safe because whatever reads a slot reads its valid
    // bit first (doc/internals/penumbra4/structure.md, "The stage
    // contract"). The issue decision ends the hazard compare, so clearing
    // the slot when nothing issues would put it on the reset of every flop
    // here.
    always_comb begin
        pair_d = pair_q;
        if (!i_hold) begin
            pair_d.y       = slot;
            pair_d.y.valid = issue;
            pair_d.older   = SLOT_Y;
        end
        if (i_flush) begin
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

    always_comb begin
        o_taken    = '0;
        o_taken[0] = takes_head;
    end

    assign o_pair = pair_q;

    logic unused_head;
    assign unused_head = ^{i_head[HEAD_WIDTH-1:1], i_head_valid[HEAD_WIDTH-1:1], i_read_value[1:0]};

    // ── Contract ─────────────────────────────────────────────────
    // The stage contract (doc/internals/penumbra4/structure.md): a held
    // stage keeps its pair, and a flush empties it.
    assert property (@(posedge i_clk) disable iff (i_rst)
        (i_hold && !i_flush) |=> $stable(pair_q))
        else $fatal(1, "penumbra4_stage_id: the pair changed while EX held it");
    assert property (@(posedge i_clk) disable iff (i_rst)
        i_flush |=> !(pair_q.x.valid || pair_q.y.valid))
        else $fatal(1, "penumbra4_stage_id: a flush left an op in the register");

endmodule
