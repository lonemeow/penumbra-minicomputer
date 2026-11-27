// Unit-test wrapper for penumbra4_decode, for tb_penumbra4_decode.
//
// Decode emits one packed op_t, which Verilator would hand the testbench
// as an opaque wide vector. The wrapper brings each field out as a port
// of its own, so the package stays the one statement of the layout and
// the testbench reads the op by field.

module penumbra4_decode_test
    import penumbra_pkg::*;
    import penumbra4_pkg::*;
(
    input  logic [31:0] i_insn,
    input  logic [31:0] i_pc,
    input  logic        i_pred_taken,
    input  logic [31:0] i_pred_target,
    input  logic        i_fault_valid,
    input  logic [3:0]  i_fault_vector,
    input  logic [3:0]  i_fault_status_type,
    input  logic [2:0]  i_fault_access,

    output logic [3:0]  o_op_class,
    output logic [3:0]  o_alu_fn,
    output logic        o_src_a_en,
    output logic        o_src_a_user,
    output logic [3:0]  o_src_a_index,
    output logic        o_src_b_en,
    output logic        o_src_b_user,
    output logic [3:0]  o_src_b_index,
    output logic        o_b_is_imm,
    output logic [31:0] o_imm,
    output logic        o_dst_en,
    output logic        o_dst_user,
    output logic [3:0]  o_dst_index,
    output logic        o_dst2_en,
    output logic        o_dst2_user,
    output logic [3:0]  o_dst2_index,
    output logic        o_reads_flags,
    output logic        o_writes_flags,
    output logic [3:0]  o_cond,
    output logic        o_indirect,
    output logic [31:0] o_target,
    output logic        o_store,
    output logic [1:0]  o_size,
    output logic        o_sign_extend,
    output logic [4:0]  o_funit_op,
    output logic [3:0]  o_sysdev,
    output logic [3:0]  o_sysreg,
    output logic [3:0]  o_spr,
    output logic        o_irq_enable,
    output logic        o_privileged,
    output logic [31:0] o_pc,
    output logic        o_pred_taken,
    output logic [31:0] o_pred_target,
    output logic        o_fault_valid,
    output logic [3:0]  o_fault_vector,
    output logic [3:0]  o_fault_status_type,
    output logic [2:0]  o_fault_access
);

    prediction_t prediction;
    fault_t      fetch_fault;
    op_t         op;

    always_comb begin
        prediction.taken        = i_pred_taken;
        prediction.target       = i_pred_target;
        fetch_fault.valid       = i_fault_valid;
        fetch_fault.vector      = i_fault_vector;
        fetch_fault.status_type = i_fault_status_type;
        fetch_fault.access      = i_fault_access;
    end

    penumbra4_decode u_decode (
        .i_insn        (insn_t'(i_insn)),
        .i_pc          (i_pc),
        .i_prediction  (prediction),
        .i_fetch_fault (fetch_fault),
        .o_op          (op)
    );

    assign o_op_class          = op.op_class;
    assign o_alu_fn            = op.alu_fn;
    assign o_src_a_en          = op.src_a.en;
    assign o_src_a_user        = op.src_a.user;
    assign o_src_a_index       = op.src_a.index;
    assign o_src_b_en          = op.src_b.en;
    assign o_src_b_user        = op.src_b.user;
    assign o_src_b_index       = op.src_b.index;
    assign o_b_is_imm          = op.b_is_imm;
    assign o_imm               = op.imm;
    assign o_dst_en            = op.dst.en;
    assign o_dst_user          = op.dst.user;
    assign o_dst_index         = op.dst.index;
    assign o_dst2_en           = op.dst2.en;
    assign o_dst2_user         = op.dst2.user;
    assign o_dst2_index        = op.dst2.index;
    assign o_reads_flags       = op.reads_flags;
    assign o_writes_flags      = op.writes_flags;
    assign o_cond              = op.cond;
    assign o_indirect          = op.indirect;
    assign o_target            = op.target;
    assign o_store             = op.store;
    assign o_size              = op.size;
    assign o_sign_extend       = op.sign_extend;
    assign o_funit_op          = op.funit_op;
    assign o_sysdev            = op.sysdev;
    assign o_sysreg            = op.sysreg;
    assign o_spr               = op.spr;
    assign o_irq_enable        = op.irq_enable;
    assign o_privileged        = op.privileged;
    assign o_pc                = op.pc;
    assign o_pred_taken        = op.prediction.taken;
    assign o_pred_target       = op.prediction.target;
    assign o_fault_valid       = op.fault.valid;
    assign o_fault_vector      = op.fault.vector;
    assign o_fault_status_type = op.fault.status_type;
    assign o_fault_access      = op.fault.access;

endmodule
