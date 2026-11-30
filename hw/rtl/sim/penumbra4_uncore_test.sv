// Unit-test wrapper for penumbra4_uncore, for tb_penumbra4_uncore.
//
// The uncore's ports carry the core-to-uncore port's structs; the wrapper
// brings their fields out as ports, so the testbench plays both requesters,
// the store side, WB's taking of a deferred bus fault, and the device on
// the external bus. The fetch side only reads, so its request's we is low;
// its lanes and data are the testbench's, which holds them through the
// request as the port asks of every field.

module penumbra4_uncore_test
    import penumbra_pkg::*;
    import penumbra4_pkg::*;
(
    input  logic                 i_clk,
    input  logic                 i_rst,

    // ── The fetch side ───────────────────────────────────────────
    input  logic                 i_fetch_valid,
    input  logic                 i_fetch_cacheable,
    input  logic [31:0]          i_fetch_addr,
    input  logic [3:0]           i_fetch_byte_en,
    input  logic [31:0]          i_fetch_wdata,
    output logic                 o_fetch_done,

    // ── The data side ────────────────────────────────────────────
    input  logic                 i_data_valid,
    input  logic                 i_data_cacheable,
    input  logic [31:0]          i_data_addr,
    input  logic                 i_data_we,
    input  logic [3:0]           i_data_byte_en,
    input  logic [31:0]          i_data_wdata,
    output logic                 o_data_done,

    output logic                 o_fault,
    output logic [3:0][31:0]     o_line,

    // ── The store side ───────────────────────────────────────────
    input  logic                 i_store_enq,
    input  logic [31:0]          i_store_addr,
    input  logic [3:0]           i_store_byte_en,
    input  logic [31:0]          i_store_wdata,
    output logic                 o_store_full,
    output logic                 o_store_empty,

    // ── The deferred bus fault ───────────────────────────────────
    output logic                 o_deferred_valid,
    output logic [31:0]          o_deferred_addr,
    input  logic                 i_deferred_taken,

    // ── External bus ─────────────────────────────────────────────
    output logic [31:0]          o_bus_addr,
    output logic [31:0]          o_bus_wdata,
    output logic [3:0]           o_bus_byte_en,
    output logic                 o_bus_re,
    output logic                 o_bus_we,
    input  logic [31:0]          i_bus_rdata,
    input  logic                 i_bus_ack,
    input  logic                 i_bus_fault
);

    uncore_req_t     fetch_req, data_req;
    store_t          store;
    deferred_fault_t deferred;
    line_t           line;

    always_comb begin
        fetch_req.cacheable = i_fetch_cacheable;
        fetch_req.addr      = i_fetch_addr;
        fetch_req.we        = 1'b0;
        fetch_req.byte_en   = i_fetch_byte_en;
        fetch_req.wdata     = i_fetch_wdata;

        data_req.cacheable  = i_data_cacheable;
        data_req.addr       = i_data_addr;
        data_req.we         = i_data_we;
        data_req.byte_en    = i_data_byte_en;
        data_req.wdata      = i_data_wdata;

        store.addr          = i_store_addr;
        store.byte_en       = i_store_byte_en;
        store.wdata         = i_store_wdata;
    end

    penumbra4_uncore u_uncore (
        .i_clk            (i_clk),
        .i_rst            (i_rst),
        .i_fetch_valid    (i_fetch_valid),
        .i_fetch_req      (fetch_req),
        .o_fetch_done     (o_fetch_done),
        .i_data_valid     (i_data_valid),
        .i_data_req       (data_req),
        .o_data_done      (o_data_done),
        .o_fault          (o_fault),
        .o_line           (line),
        .i_store_enq      (i_store_enq),
        .i_store          (store),
        .o_store_full     (o_store_full),
        .o_store_empty    (o_store_empty),
        .o_deferred       (deferred),
        .i_deferred_taken (i_deferred_taken),
        .o_bus_addr       (o_bus_addr),
        .o_bus_wdata      (o_bus_wdata),
        .o_bus_byte_en    (o_bus_byte_en),
        .o_bus_re         (o_bus_re),
        .o_bus_we         (o_bus_we),
        .i_bus_rdata      (i_bus_rdata),
        .i_bus_ack        (i_bus_ack),
        .i_bus_fault      (i_bus_fault)
    );

    assign o_line           = line;
    assign o_deferred_valid = deferred.valid;
    assign o_deferred_addr  = deferred.addr;

endmodule
