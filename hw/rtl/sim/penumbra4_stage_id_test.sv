// Unit-test wrapper for penumbra4_stage_id, for tb_penumbra4_stage_id.
//
// ID reads a few fields of the head's op and of each op in flight, and
// passes the head's op on whole. The wrapper builds the head and the pairs
// in flight from junk inputs and brings out as ports only the fields ID
// reads: the testbench drives those and randomizes the rest, so an output
// that moved with the junk would show ID reading a field it has no
// business with. The head's own destinations and flag write are among the
// ports, as ID reads them again once the op sits in its register.
//
// The op ID issued comes back as raw bits beside the head's, each with its
// fault cleared, so the testbench checks that ID passed every other field
// on without restating op_t's layout; the fault, which ID may set, comes
// out by field. Beside them is the trap op the package's trap_op builds at
// the head's PC, which ID issues in the head's place for a deferred bus
// fault or an interrupt; the decode testbench checks what trap_op builds.

module penumbra4_stage_id_test
    import penumbra_pkg::*;
    import penumbra4_pkg::*;
#(
    localparam int HEAD_WIDTH = 3,
    localparam int LATER      = 4,
    localparam int SLOTS      = 2 * LATER      // the later stages' slots, each pair's X then Y
)(
    input  logic                              i_clk,
    input  logic                              i_rst,
    input  logic                              i_hold,
    input  logic                              i_flush,

    // The queue's head: every entry from junk, with the fields ID reads of
    // the first over it.
    input  logic [HEAD_WIDTH*$bits(op_t)-1:0] i_head_junk,
    input  logic [HEAD_WIDTH-1:0]             i_head_valid,
    input  logic [3:0]                        i_op_class,
    input  logic                              i_src_a_en,
    input  logic                              i_src_a_user,
    input  logic [3:0]                        i_src_a_index,
    input  logic                              i_src_b_en,
    input  logic                              i_src_b_user,
    input  logic [3:0]                        i_src_b_index,
    input  logic                              i_dst_en,
    input  logic                              i_dst_user,
    input  logic [3:0]                        i_dst_index,
    input  logic                              i_dst2_en,
    input  logic                              i_dst2_user,
    input  logic [3:0]                        i_dst2_index,
    input  logic                              i_reads_flags,
    input  logic                              i_writes_flags,
    input  logic                              i_privileged,
    input  logic                              i_irq_enable,
    input  logic [3:0]                        i_spr,
    input  logic [31:0]                       i_pc,
    input  logic                              i_fault_valid,
    input  logic [3:0]                        i_fault_vector,
    input  logic [3:0]                        i_fault_status_type,
    input  logic [2:0]                        i_fault_access,
    // The deferred bus fault the uncore holds.
    input  logic                              i_deferred_valid,
    input  logic [31:0]                       i_deferred_addr,
    input  logic                              i_store_empty,
    // The interrupt lines.
    input  logic                              i_irq_timer,
    input  logic                              i_irq_ext,

    // The later stages' pairs: from junk, with what ID reads of each slot.
    input  logic [LATER*$bits(pair_t)-1:0]    i_flight_junk,
    input  logic [SLOTS-1:0]                  i_flight_valid,
    input  logic [SLOTS-1:0][3:0]             i_flight_op_class,
    input  logic [SLOTS-1:0]                  i_flight_dst_en,
    input  logic [SLOTS-1:0]                  i_flight_dst_user,
    input  logic [SLOTS-1:0][3:0]             i_flight_dst_index,
    input  logic [SLOTS-1:0]                  i_flight_dst2_en,
    input  logic [SLOTS-1:0]                  i_flight_dst2_user,
    input  logic [SLOTS-1:0][3:0]             i_flight_dst2_index,
    input  logic [SLOTS-1:0]                  i_flight_writes_flags,

    input  logic [31:0]                       i_sr,
    input  logic [31:0]                       i_epc,
    input  logic [31:0]                       i_esr,
    input  logic [3:0][31:0]                  i_scratch,

    output logic [3:0][3:0]                   o_read_phys,
    input  logic [3:0][31:0]                  i_read_value,

    output logic [1:0]                        o_taken,

    // The head's op as built, its fault cleared, and the trap op at its PC.
    output logic [$bits(op_t)-1:0]            o_head_op_rest,
    output logic [$bits(op_t)-1:0]            o_trap_op_rest,

    // ID's register.
    output logic                              o_x_valid,
    output logic                              o_y_valid,
    output logic [$bits(op_t)-1:0]            o_y_op_rest,
    output logic                              o_y_fault_valid,
    output logic [3:0]                        o_y_fault_vector,
    output logic [3:0]                        o_y_fault_status_type,
    output logic [2:0]                        o_y_fault_access,
    output logic [31:0]                       o_y_a,
    output logic [31:0]                       o_y_b,
    output logic [3:0]                        o_y_flags,
    // The fields no stage has reached by ID's register.
    output logic [31:0]                       o_y_result,
    output logic [31:0]                       o_y_result2,
    output logic [31:0]                       o_y_addr,
    output logic [3:0]                        o_y_byte_en,
    output logic [31:0]                       o_y_wdata,
    output logic                              o_y_access_pending,

    // The junk inputs' widths, so the testbench drives no bit past them.
    output logic [31:0]                       o_head_bits,
    output logic [31:0]                       o_flight_bits
);

    op_t   [HEAD_WIDTH-1:0] head;
    op_t                    head_rest, y_rest;
    pair_t [LATER-1:0]      in_flight;
    slot_t [SLOTS-1:0]      flight;
    pair_t                  pair;

    function automatic reg_ref_t ref_of(logic en, logic user, logic [3:0] index);
        reg_ref_t ref_;
        ref_.en    = en;
        ref_.user  = user;
        ref_.index = index;
        return ref_;
    endfunction

    always_comb begin
        head                      = i_head_junk;
        head[0].op_class          = op_class_e'(i_op_class);
        head[0].src_a             = ref_of(i_src_a_en, i_src_a_user, i_src_a_index);
        head[0].src_b             = ref_of(i_src_b_en, i_src_b_user, i_src_b_index);
        head[0].dst               = ref_of(i_dst_en, i_dst_user, i_dst_index);
        head[0].dst2              = ref_of(i_dst2_en, i_dst2_user, i_dst2_index);
        head[0].reads_flags       = i_reads_flags;
        head[0].writes_flags      = i_writes_flags;
        head[0].privileged        = i_privileged;
        head[0].irq_enable        = i_irq_enable;
        head[0].spr               = i_spr;
        head[0].pc                = i_pc;
        head[0].fault.valid       = i_fault_valid;
        head[0].fault.vector      = i_fault_vector;
        head[0].fault.status_type = i_fault_status_type;
        head[0].fault.access      = i_fault_access;

        head_rest                  = head[0];
        head_rest.fault            = '0;
        o_head_op_rest             = head_rest;
        o_trap_op_rest             = trap_op('0, i_pc, '0);
    end

    deferred_fault_t deferred;

    assign deferred.valid = i_deferred_valid;
    assign deferred.addr  = i_deferred_addr;

    always_comb begin
        in_flight = i_flight_junk;
        for (int s = 0; s < LATER; s++) begin
            flight[2 * s]     = in_flight[s].x;
            flight[2 * s + 1] = in_flight[s].y;
        end
        for (int f = 0; f < SLOTS; f++) begin
            flight[f].valid           = i_flight_valid[f];
            flight[f].op.op_class     = op_class_e'(i_flight_op_class[f]);
            flight[f].op.dst          = ref_of(i_flight_dst_en[f], i_flight_dst_user[f],
                                               i_flight_dst_index[f]);
            flight[f].op.dst2         = ref_of(i_flight_dst2_en[f], i_flight_dst2_user[f],
                                               i_flight_dst2_index[f]);
            flight[f].op.writes_flags = i_flight_writes_flags[f];
        end
        for (int s = 0; s < LATER; s++) begin
            in_flight[s].x = flight[2 * s];
            in_flight[s].y = flight[2 * s + 1];
        end
    end

    penumbra4_stage_id #(
        .HEAD_WIDTH (HEAD_WIDTH),
        .LATER      (LATER)
    ) u_id (
        .i_clk         (i_clk),
        .i_rst         (i_rst),
        .i_head        (head),
        .i_head_valid  (i_head_valid),
        .o_taken       (o_taken),
        .i_flush       (i_flush),
        .i_hold        (i_hold),
        .i_in_flight   (in_flight),
        .i_deferred    (deferred),
        .i_store_empty (i_store_empty),
        .i_irq_timer   (i_irq_timer),
        .i_irq_ext     (i_irq_ext),
        .i_sr          (sr_t'(i_sr)),
        .i_epc         (i_epc),
        .i_esr         (i_esr),
        .i_scratch     (i_scratch),
        .o_read_phys   (o_read_phys),
        .i_read_value  (i_read_value),
        .o_pair        (pair)
    );

    always_comb begin
        o_x_valid             = pair.x.valid;
        o_y_valid             = pair.y.valid;
        y_rest                = pair.y.op;
        y_rest.fault          = '0;
        o_y_op_rest           = y_rest;
        o_y_fault_valid       = pair.y.op.fault.valid;
        o_y_fault_vector      = pair.y.op.fault.vector;
        o_y_fault_status_type = pair.y.op.fault.status_type;
        o_y_fault_access      = pair.y.op.fault.access;
        o_y_a                 = pair.y.a;
        o_y_b                 = pair.y.b;
        o_y_flags             = pair.y.flags;
        o_y_result            = pair.y.result;
        o_y_result2           = pair.y.result2;
        o_y_addr              = pair.y.addr;
        o_y_byte_en           = pair.y.byte_en;
        o_y_wdata             = pair.y.wdata;
        o_y_access_pending    = pair.y.access_pending;
    end

    assign o_head_bits   = HEAD_WIDTH * $bits(op_t);
    assign o_flight_bits = LATER * $bits(pair_t);

    logic unused_pair;
    assign unused_pair = ^{pair.x, pair.older};

endmodule
