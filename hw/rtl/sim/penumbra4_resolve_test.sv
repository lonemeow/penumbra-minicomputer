// Unit-test wrapper for penumbra4_resolve, for tb_penumbra4_resolve.
//
// Resolve takes a whole slot and reads a few of its fields. The wrapper
// brings those fields out as ports and fills every other bit of the slot
// from i_junk, so the testbench can drive the fields resolve reads and
// randomize the rest: an output that moved with the junk would show
// resolve reading a field it has no business with.

module penumbra4_resolve_test
    import penumbra_pkg::*;
    import penumbra4_pkg::*;
(
    input  logic [$bits(slot_t)-1:0] i_junk,

    input  logic                     i_valid,
    input  logic [3:0]               i_op_class,
    input  logic [3:0]               i_cond,
    input  logic                     i_indirect,
    input  logic [31:0]              i_target,
    input  logic [31:0]              i_pc,
    input  logic                     i_pred_taken,
    input  logic [31:0]              i_pred_target,
    input  logic [31:0]              i_a,
    input  logic [3:0]               i_flags,       // flags_t: {v, c, z, n}

    output logic [31:0]              o_next_pc,
    output logic                     o_mispredict,

    // i_junk's width, so the testbench drives no bit past it.
    output logic [31:0]              o_slot_bits
);

    slot_t slot;

    always_comb begin
        slot                          = slot_t'(i_junk);
        slot.valid                    = i_valid;
        slot.op.op_class              = op_class_e'(i_op_class);
        slot.op.cond                  = i_cond;
        slot.op.indirect              = i_indirect;
        slot.op.target                = i_target;
        slot.op.pc                    = i_pc;
        slot.op.prediction.taken      = i_pred_taken;
        slot.op.prediction.target     = i_pred_target;
        slot.a                        = i_a;
        slot.flags                    = flags_t'(i_flags);
    end

    penumbra4_resolve u_resolve (
        .i_slot       (slot),
        .o_next_pc    (o_next_pc),
        .o_mispredict (o_mispredict)
    );

    assign o_slot_bits = $bits(slot_t);

endmodule
