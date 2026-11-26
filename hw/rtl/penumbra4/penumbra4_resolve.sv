// penumbra4_resolve — where an op goes, and whether fetch went there.
//
// Combinational, for slot Y. A transfer that is taken goes to its target,
// from the instruction or, for JMP and JALR, from src_a's value; every
// other op goes to the word after it. Fetch went where the op's prediction
// says, and a direct transfer predicted taken was predicted to its own
// target (prediction_t). So fetch went wrong exactly when it went the
// wrong way, or, for JMP and JALR, the right way to the wrong target.
//
// A prediction the wrong way counts as a misprediction even when both ways
// lead to the next word, though fetch is already there. That is safe
// because the redirect goes to the word the op goes to; it costs a flush.

module penumbra4_resolve
    import penumbra_pkg::*;
    import penumbra4_pkg::*;
(
    // A slot carries more than resolve reads of it.
    /* verilator lint_off UNUSEDSIGNAL */
    input  slot_t  i_slot,
    /* verilator lint_on UNUSEDSIGNAL */
    output vaddr_t o_next_pc,
    output logic   o_mispredict
);

    /* verilator lint_off UNUSEDSIGNAL */
    op_t    op;
    /* verilator lint_on UNUSEDSIGNAL */
    logic   condition;
    logic   taken;
    vaddr_t fall_through;
    vaddr_t taken_target;
    logic   wrong_way;
    logic   wrong_target;

    assign op           = i_slot.op;
    assign fall_through = op.pc + vaddr_t'(4);

    cond_eval u_cond_eval (
        .i_flag_z (i_slot.flags.z),
        .i_flag_n (i_slot.flags.n),
        .i_flag_c (i_slot.flags.c),
        .i_flag_v (i_slot.flags.v),
        .i_cond   (op.cond),
        .o_taken  (condition)
    );

    assign taken = (op.op_class == OPC_BRANCH) && (op.indirect || condition);

    always_comb begin
        if (op.indirect) begin
            taken_target = vaddr_t'(i_slot.a);
        end else begin
            taken_target = op.target;
        end

        if (taken) begin
            o_next_pc = taken_target;
        end else begin
            o_next_pc = fall_through;
        end
    end

    // The direction is one bit for every op. A direct transfer's predicted
    // target is its own (prediction_t), so only an indirect transfer's,
    // from a register, needs comparing. The compare need not ask whether
    // fetch predicted taken: an indirect transfer is always taken, so one
    // predicted not taken already went the wrong way.
    assign wrong_way    = (taken != op.prediction.taken);
    assign wrong_target = (op.op_class == OPC_BRANCH) && op.indirect
                       && (vaddr_t'(i_slot.a) != op.prediction.target);

    assign o_mispredict = i_slot.valid && (wrong_way || wrong_target);

endmodule
