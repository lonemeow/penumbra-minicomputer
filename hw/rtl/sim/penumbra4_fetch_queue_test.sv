// Unit-test wrapper for penumbra4_fetch_queue, for
// tb_penumbra4_fetch_queue.
//
// The queue is built twice, each with its own ports. QUEUE_LINE is one line
// deep, as the core builds it. With room meaning a whole line fits, that
// queue takes a line only when it is empty, so it never enqueues and
// dequeues in one cycle. QUEUE_DEEP is two lines deep, so it reaches the
// cycles where an enqueue lands behind entries ID is taking.
//
// Each entry is a 32-bit tag. The queue's entry type is a parameter it never
// looks inside, so a tag shows which entry reached the head, and a narrower
// or wider payload would test nothing more.

module penumbra4_fetch_queue_test
    import penumbra4_pkg::*;
#(
    localparam int QUEUES     = 2,
    localparam int ENQ_WIDTH  = LINE_WORDS,
    localparam int HEAD_WIDTH = 3
)(
    input  logic                                          i_clk,
    input  logic                                          i_rst,

    // Each port is indexed by queue: QUEUE_LINE, then QUEUE_DEEP.
    input  logic [QUEUES-1:0]                             i_flush,
    input  logic [QUEUES-1:0]                             i_enq,
    input  logic [QUEUES-1:0][ENQ_WIDTH-1:0][31:0]        i_entries,
    input  logic [QUEUES-1:0][$clog2(ENQ_WIDTH+1)-1:0]    i_enq_count,
    output logic [QUEUES-1:0]                             o_room,
    output logic [QUEUES-1:0][HEAD_WIDTH-1:0][31:0]       o_head,
    output logic [QUEUES-1:0][HEAD_WIDTH-1:0]             o_head_valid,
    input  logic [QUEUES-1:0][$clog2(HEAD_WIDTH+1)-1:0]   i_deq_count
);

    typedef logic [31:0] tag_t;

    localparam int QUEUE_LINE = 0;
    localparam int QUEUE_DEEP = 1;

    penumbra4_fetch_queue #(
        .entry_t    (tag_t),
        .DEPTH      (LINE_WORDS),
        .ENQ_WIDTH  (ENQ_WIDTH),
        .HEAD_WIDTH (HEAD_WIDTH)
    ) u_line (
        .i_clk        (i_clk),
        .i_rst        (i_rst),
        .i_flush      (i_flush[QUEUE_LINE]),
        .i_enq        (i_enq[QUEUE_LINE]),
        .i_entries    (i_entries[QUEUE_LINE]),
        .i_enq_count  (i_enq_count[QUEUE_LINE]),
        .o_room       (o_room[QUEUE_LINE]),
        .o_head       (o_head[QUEUE_LINE]),
        .o_head_valid (o_head_valid[QUEUE_LINE]),
        .i_deq_count  (i_deq_count[QUEUE_LINE])
    );

    penumbra4_fetch_queue #(
        .entry_t    (tag_t),
        .DEPTH      (2 * LINE_WORDS),
        .ENQ_WIDTH  (ENQ_WIDTH),
        .HEAD_WIDTH (HEAD_WIDTH)
    ) u_deep (
        .i_clk        (i_clk),
        .i_rst        (i_rst),
        .i_flush      (i_flush[QUEUE_DEEP]),
        .i_enq        (i_enq[QUEUE_DEEP]),
        .i_entries    (i_entries[QUEUE_DEEP]),
        .i_enq_count  (i_enq_count[QUEUE_DEEP]),
        .o_room       (o_room[QUEUE_DEEP]),
        .o_head       (o_head[QUEUE_DEEP]),
        .o_head_valid (o_head_valid[QUEUE_DEEP]),
        .i_deq_count  (i_deq_count[QUEUE_DEEP])
    );

endmodule
