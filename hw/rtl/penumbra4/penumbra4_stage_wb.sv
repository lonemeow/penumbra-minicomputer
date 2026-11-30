// penumbra4_stage_wb — WB: makes the pair's effects architectural, or
// takes its trap.
//
// WB decides from the pair MEM2 holds and registers every effect, so the
// register writes, the status writes, the redirect and the flush all leave
// flops and land a cycle later. A flush clears every stage, MEM2's
// register among them, so the pair that reached MEM2's register behind a
// trap or an ERET is never committed.
//
// A pair whose access the L1-D still carries waits here: WB decides
// nothing from it and holds it, and MEM2 puts the access's word or fault
// into it at the L1-D's done (doc/internals/penumbra4/structure.md, "A
// missed load holds its pair at WB").
//
// A fault takes its trap: the status saves the op's PC and SR, and fetch
// reads the vector. A fault that carries an address also goes to the MMU's
// fault registers, with this address:
//   - a fetch's fault, the op's PC;
//   - a load's or a store's, the access's address;
//   - a deferred bus fault, its write's physical address, and no mode,
//     which it does not report (doc/system/mmu.md, "FAULT_STATUS Layout").
// A deferred bus fault's trap also tells the uncore, which holds the fault
// until then.
//
// ERET takes ESR's image for the SR and redirects to EPC. A WRSYS resyncs:
// WB redirects to the instruction after it and flushes what was fetched
// before its write landed, since every later instruction must observe the
// write, its own fetch included (doc/system/sysregs.md). A BREAK's trap
// pulses program end (doc/internals/build-system.md, "The machine layer").

module penumbra4_stage_wb
    import penumbra_pkg::*;
    import penumbra4_pkg::*;
(
    input  logic              i_clk,
    input  logic              i_rst,

    input  pair_t             i_pair,
    input  logic              i_supervisor,   // SR.S as committed
    input  word_t             i_epc,
    output logic              o_hold,

    output pair_t             o_committed,    // the pair that commits this cycle
    output reg_write_t [1:0]  o_reg_write,
    output status_write_t     o_status_write,
    output wb_redirect_t      o_redirect,
    output logic              o_flush,
    output fault_record_t     o_fault_record,
    output logic              o_deferred_taken,
    output logic [1:0]        o_retire_count,
    output logic              o_prog_end
);

    typedef struct packed {
        pair_t             committed;
        reg_write_t [1:0]  reg_write;
        status_write_t     status_write;
        wb_redirect_t      redirect;
        logic              flush;
        fault_record_t     fault_record;
        logic              deferred_taken;
        logic [1:0]        retire_count;
        logic              prog_end;
    } effects_t;

    effects_t effects_q, effects_d;

    function automatic reg_write_t reg_write(reg_ref_t dst, word_t value, logic supervisor);
        reg_write_t write;
        write.en    = dst.en;
        write.phys = phys_reg_of(dst, supervisor);
        write.value = value;
        return write;
    endfunction

    // A slot carries more than WB reads of it.
    /* verilator lint_off UNUSEDSIGNAL */
    slot_t y;
    /* verilator lint_on UNUSEDSIGNAL */

    assign y = i_pair.y;

    // An effect's contents load every cycle from the pair MEM2 holds, and
    // only its enable, valid bit or count takes the decision to commit.
    // That is safe because each reader takes an effect only under its
    // enable: the register file under a write's en, the status under its
    // write enables, IF1 under the redirect's valid bit, the MMU under the
    // fault record's, and ID and the commit ports under the committed
    // slot's. Building each effect inside the decision would put it on the
    // reset of every flop here (doc/internals/penumbra4/structure.md, "The
    // stage contract").
    logic commits;      // the pair leaves MEM2 for WB's effects
    logic retires;      // it commits, and takes no trap
    logic writes_dst;   // its op writes dst through the first port
    logic deferred;     // its fault is a deferred bus fault

    assign commits    = y.valid && !y.access_pending && !effects_q.flush;
    assign retires    = commits && !y.op.fault.valid;
    assign deferred   = y.op.fault.status_type == FAULT_DEFERRED_BUS;
    assign writes_dst = (y.op.op_class inside {OPC_ALU, OPC_BRANCH, OPC_MEM, OPC_RDSPR,
                                               OPC_RDSYS, OPC_FUNIT})
                     || (y.op.op_class == OPC_WRSPR && y.op.spr == SPR_USP);

    always_comb begin
        effects_d.committed               = i_pair;
        effects_d.reg_write[0]            = reg_write(y.op.dst, y.result, i_supervisor);
        effects_d.reg_write[1]            = reg_write(y.op.dst2, y.result2, i_supervisor);
        effects_d.status_write.flags      = y.flags;
        effects_d.status_write.epc        = y.op.pc;
        effects_d.status_write.spr        = y.op.spr;
        effects_d.status_write.spr_value  = y.result;
        effects_d.status_write.irq_enable = y.op.irq_enable;
        effects_d.redirect.to_vector      = y.op.fault.valid;
        effects_d.redirect.vector         = y.op.fault.vector;
        effects_d.fault_record.status     = compose_fault_status(!i_supervisor && !deferred,
                                                                 y.op.fault.access,
                                                                 y.op.fault.status_type);
        if (y.op.fault.access == ACC_EXEC) begin
            effects_d.fault_record.addr = y.op.pc;
        end else begin
            effects_d.fault_record.addr = y.addr;
        end
        if (y.op.op_class == OPC_ERET) begin
            effects_d.redirect.target = vaddr_t'(i_epc);
        end else begin
            effects_d.redirect.target = y.op.pc + vaddr_t'(4);
        end

        effects_d.committed.x.valid        = 1'b0;
        effects_d.committed.y.valid        = commits;
        effects_d.reg_write[0].en          = retires && writes_dst && y.op.dst.en;
        effects_d.reg_write[1].en          = retires && (y.op.op_class == OPC_FUNIT) && y.op.dst2.en;
        effects_d.status_write.trap        = commits && y.op.fault.valid;
        effects_d.status_write.eret        = retires && (y.op.op_class == OPC_ERET);
        effects_d.status_write.spr_en      = retires && (y.op.op_class == OPC_WRSPR)
                                          && (y.op.spr != SPR_USP);
        effects_d.status_write.irq_mask_en = retires && (y.op.op_class == OPC_IRQ_MASK);
        effects_d.status_write.flags_en    = retires && y.op.writes_flags
                                          && (y.op.op_class != OPC_ERET);
        effects_d.redirect.valid           = commits
                                          && (y.op.fault.valid
                                              || y.op.op_class inside {OPC_ERET, OPC_WRSYS});
        effects_d.flush                    = effects_d.redirect.valid;
        effects_d.fault_record.valid       = commits && y.op.fault.valid
                                          && (y.op.fault.status_type != FAULT_NONE);
        effects_d.deferred_taken           = commits && y.op.fault.valid && deferred;
        effects_d.retire_count             = {1'b0, retires};
        effects_d.prog_end                 = commits && y.op.fault.valid
                                          && (y.op.fault.vector == VEC_BREAK);
    end

    always_ff @(posedge i_clk) begin
        effects_q <= effects_d;
        if (i_rst) begin
            effects_q.committed.x.valid        <= 1'b0;
            effects_q.committed.y.valid        <= 1'b0;
            effects_q.reg_write[0].en          <= 1'b0;
            effects_q.reg_write[1].en          <= 1'b0;
            effects_q.status_write.trap        <= 1'b0;
            effects_q.status_write.eret        <= 1'b0;
            effects_q.status_write.spr_en      <= 1'b0;
            effects_q.status_write.irq_mask_en <= 1'b0;
            effects_q.status_write.flags_en    <= 1'b0;
            effects_q.redirect.valid           <= 1'b0;
            effects_q.flush                    <= 1'b0;
            effects_q.fault_record.valid       <= 1'b0;
            effects_q.deferred_taken           <= 1'b0;
            effects_q.retire_count             <= '0;
            effects_q.prog_end                 <= 1'b0;
        end
    end

    // A flush lands a cycle after WB decides it, and in that cycle the pair
    // behind could leave MEM2 and hand the L1-D an access nothing can
    // recall. Holding while deciding keeps it in MEM1's register for the
    // flush to clear (doc/internals/penumbra4/structure.md, "A trap holds
    // the pair behind it"). The decision reads only MEM2's register, so the
    // hold stays early.
    assign o_hold         = (y.valid && y.access_pending) || effects_d.flush;
    assign o_committed    = effects_q.committed;
    assign o_reg_write    = effects_q.reg_write;
    assign o_status_write = effects_q.status_write;
    assign o_redirect     = effects_q.redirect;
    assign o_flush        = effects_q.flush;
    assign o_fault_record   = effects_q.fault_record;
    assign o_deferred_taken = effects_q.deferred_taken;
    assign o_retire_count = effects_q.retire_count;
    assign o_prog_end     = effects_q.prog_end;

    // ── Contract ─────────────────────────────────────────────────
    always_ff @(posedge i_clk) begin
        if (!i_rst && i_pair.x.valid) begin
            assert (1'b0)
                else $fatal(1, "penumbra4_stage_wb: an op in slot X, which WB does not carry");
        end
    end

    // A trap is precise: the op that takes it changes nothing but the save
    // state and fetch's path, and retires nothing.
    assert property (@(posedge i_clk) disable iff (i_rst)
        effects_d.status_write.trap |->
            !(effects_d.reg_write[0].en || effects_d.reg_write[1].en
              || effects_d.status_write.flags_en || effects_d.status_write.spr_en
              || effects_d.status_write.irq_mask_en || effects_d.status_write.eret)
            && effects_d.retire_count == 2'd0)
        else $fatal(1, "penumbra4_stage_wb: the trap at 0x%08x also committed its op's effects",
                    y.op.pc);

    // A flush comes with the redirect fetch goes on from.
    assert property (@(posedge i_clk) disable iff (i_rst)
        effects_d.flush |-> effects_d.redirect.valid)
        else $fatal(1, "penumbra4_stage_wb: a flush at 0x%08x with nowhere for fetch to go",
                    y.op.pc);

    // ── Order ────────────────────────────────────────────────────
    // Each op commits where the one before it sent control, so an op from
    // a path a flush should have cleared, or one a hold lost or doubled,
    // stops the simulation as it commits. Where an op sends control is
    // resolve's answer, the one EX steered by, or WB's own redirect.
    //
    // next_pc_q is where the next op must commit, and next_pc_known_q says
    // whether WB knows it: not from reset, nor after a trap, whose
    // handler's address only IF1 reads.
    slot_t  committed;
    vaddr_t committed_next_pc;
    vaddr_t next_pc_q, next_pc_d;
    logic   next_pc_known_q, next_pc_known_d;

    assign committed = effects_q.committed.y;

    /* verilator lint_off PINCONNECTEMPTY */
    penumbra4_resolve u_committed_resolve (
        .i_slot       (committed),
        .o_next_pc    (committed_next_pc),
        .o_mispredict ()
    );
    /* verilator lint_on PINCONNECTEMPTY */

    always_comb begin
        next_pc_d       = next_pc_q;
        next_pc_known_d = next_pc_known_q;
        if (committed.valid) begin
            next_pc_known_d = 1'b1;
            if (effects_q.redirect.to_vector) begin
                next_pc_known_d = 1'b0;
            end else if (effects_q.redirect.valid) begin
                next_pc_d = effects_q.redirect.target;
            end else begin
                next_pc_d = committed_next_pc;
            end
        end
    end

    always_ff @(posedge i_clk) begin
        if (i_rst) begin
            next_pc_known_q <= 1'b0;
        end else begin
            next_pc_known_q <= next_pc_known_d;
        end
    end

    always_ff @(posedge i_clk) begin
        next_pc_q <= next_pc_d;
    end

    assert property (@(posedge i_clk) disable iff (i_rst)
        (committed.valid && next_pc_known_q) |-> (committed.op.pc == next_pc_q))
        else $fatal(1, "penumbra4_stage_wb: an op committed at 0x%08x where control went to 0x%08x",
                    committed.op.pc, next_pc_q);

endmodule
