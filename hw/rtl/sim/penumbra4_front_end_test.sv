// Unit-test wrapper for the front end, for tb_penumbra4_front_end.
//
// IF1, IF2 and the fetch queue are wired as penumbra4_core wires them: IF1's
// register is the fetch IF2 holds, IF2's relaunch goes back to IF1, the
// queue's registered room gates both, and a redirect from EX or WB flushes
// IF2 and the queue. The queue is built as deep as the core builds it, a
// line. The testbench plays everything around them: the L1-I, the MMU's
// fetch verdict, ID taking from the head, and the redirects. WB's flush is
// its redirect's valid bit, as penumbra4_stage_wb makes it.
//
// Each op at the queue's head comes out by the fields that tell which word
// it is and what fetch made of it: its PC, its immediate, its class and its
// fault.

module penumbra4_front_end_test
    import penumbra_pkg::*;
    import penumbra4_pkg::*;
#(
    localparam int HEAD_WIDTH  = 3,
    localparam int QUEUE_DEPTH = LINE_WORDS
)(
    input  logic                             i_clk,
    input  logic                             i_rst,

    // ── The redirects ────────────────────────────────────────────
    input  logic                             i_wb_valid,
    input  logic                             i_wb_to_vector,
    input  logic [3:0]                       i_wb_vector,
    input  logic [31:0]                      i_wb_target,
    input  logic                             i_ex_valid,
    input  logic [31:0]                      i_ex_target,

    // ── The L1-I ─────────────────────────────────────────────────
    output logic                             o_launch,
    output logic [31:0]                      o_launch_vaddr,
    input  logic                             i_hit,
    input  logic [LINE_WORDS-1:0][31:0]      i_line,
    output logic                             o_miss_req,
    output logic [31:0]                      o_miss_addr,
    output logic                             o_miss_cacheable,
    output logic                             o_vector_req,
    output logic [31:0]                      o_vector_addr,
    input  logic                             i_busy,
    input  logic                             i_mmu_busy,
    input  logic                             i_done,
    input  logic [LINE_WORDS-1:0][31:0]      i_access_line,
    input  logic [31:0]                      i_access_word,
    input  logic                             i_access_fault,

    // ── The MMU's fetch verdict ──────────────────────────────────
    input  logic [31:0]                      i_paddr,
    input  logic                             i_cacheable,
    input  logic [3:0]                       i_fault,

    // ── Inside the front end ─────────────────────────────────────
    output logic                             o_slot_valid,
    output logic [31:0]                      o_slot_pc,
    output logic                             o_slot_from_access,
    output logic                             o_relaunch_valid,
    output logic [31:0]                      o_relaunch_pc,
    output logic                             o_relaunch_from_access,
    output logic                             o_enq,
    output logic [2:0]                       o_enq_count,
    output logic                             o_room,

    // ── The queue's head, and ID taking from it ──────────────────
    output logic [HEAD_WIDTH-1:0]            o_head_valid,
    output logic [HEAD_WIDTH-1:0][31:0]      o_head_pc,
    output logic [HEAD_WIDTH-1:0][31:0]      o_head_imm,
    output logic [HEAD_WIDTH-1:0][3:0]       o_head_class,
    output logic [HEAD_WIDTH-1:0]            o_head_fault_valid,
    output logic [HEAD_WIDTH-1:0][3:0]       o_head_fault_vector,
    output logic [HEAD_WIDTH-1:0][3:0]       o_head_fault_status_type,
    output logic [HEAD_WIDTH-1:0][2:0]       o_head_fault_access,
    input  logic [1:0]                       i_taken,

    output logic [31:0]                      o_queue_depth
);

    wb_redirect_t  wb_redirect;
    redirect_t     ex_redirect;
    relaunch_t     relaunch;
    fetch_slot_t   slot;
    logic          front_flush;

    logic                         queue_room;
    logic                         queue_enq;
    op_t   [LINE_WORDS-1:0]       queue_entries;
    line_count_t                  queue_enq_count;
    op_t   [HEAD_WIDTH-1:0]       queue_head;

    always_comb begin
        wb_redirect.valid     = i_wb_valid;
        wb_redirect.to_vector = i_wb_to_vector;
        wb_redirect.vector    = i_wb_vector;
        wb_redirect.target    = i_wb_target;
        ex_redirect.valid     = i_ex_valid;
        ex_redirect.target    = i_ex_target;
    end

    assign front_flush = wb_redirect.valid || ex_redirect.valid;

    penumbra4_stage_if1 u_if1 (
        .i_clk          (i_clk),
        .i_rst          (i_rst),
        .i_wb_redirect  (wb_redirect),
        .i_ex_redirect  (ex_redirect),
        .i_relaunch     (relaunch),
        .i_queue_room   (queue_room),
        .i_icache_busy  (i_busy),
        .i_mmu_busy     (i_mmu_busy),
        .i_icache_done  (i_done),
        .i_icache_word  (i_access_word),
        .o_launch       (o_launch),
        .o_launch_vaddr (o_launch_vaddr),
        .o_vector_req   (o_vector_req),
        .o_vector_addr  (o_vector_addr),
        .o_if2          (slot)
    );

    penumbra4_stage_if2 u_if2 (
        .i_slot           (slot),
        .i_flush          (front_flush),
        .i_hit            (i_hit),
        .i_line           (i_line),
        .i_access_line    (i_access_line),
        .i_access_fault   (i_access_fault),
        .i_paddr          (i_paddr),
        .i_cacheable      (i_cacheable),
        .i_fault          (i_fault),
        .i_queue_room     (queue_room),
        .o_enq            (queue_enq),
        .o_ops            (queue_entries),
        .o_count          (queue_enq_count),
        .o_miss_req       (o_miss_req),
        .o_miss_addr      (o_miss_addr),
        .o_miss_cacheable (o_miss_cacheable),
        .o_relaunch       (relaunch)
    );

    penumbra4_fetch_queue #(
        .entry_t    (op_t),
        .DEPTH      (QUEUE_DEPTH),
        .ENQ_WIDTH  (LINE_WORDS),
        .HEAD_WIDTH (HEAD_WIDTH)
    ) u_queue (
        .i_clk        (i_clk),
        .i_rst        (i_rst),
        .i_flush      (front_flush),
        .i_enq        (queue_enq),
        .i_entries    (queue_entries),
        .i_enq_count  (queue_enq_count),
        .o_room       (queue_room),
        .o_head       (queue_head),
        .o_head_valid (o_head_valid),
        .i_deq_count  (i_taken)
    );

    assign o_slot_valid           = slot.valid;
    assign o_slot_pc              = slot.pc;
    assign o_slot_from_access     = slot.from_access;
    assign o_relaunch_valid       = relaunch.valid;
    assign o_relaunch_pc          = relaunch.pc;
    assign o_relaunch_from_access = relaunch.from_access;
    assign o_enq                  = queue_enq;
    assign o_enq_count            = queue_enq_count;
    assign o_room                 = queue_room;

    always_comb begin
        for (int k = 0; k < HEAD_WIDTH; k++) begin
            o_head_pc[k]                = queue_head[k].pc;
            o_head_imm[k]               = queue_head[k].imm;
            o_head_class[k]             = queue_head[k].op_class;
            o_head_fault_valid[k]       = queue_head[k].fault.valid;
            o_head_fault_vector[k]      = queue_head[k].fault.vector;
            o_head_fault_status_type[k] = queue_head[k].fault.status_type;
            o_head_fault_access[k]      = queue_head[k].fault.access;
        end
    end

    assign o_queue_depth = QUEUE_DEPTH;

    logic unused_head;
    assign unused_head = ^queue_head;

endmodule
