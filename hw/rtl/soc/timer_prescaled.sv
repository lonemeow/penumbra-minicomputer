// timer_prescaled — the interval timer (sysreg device 7) on a tick near
// 1 MHz, prescaled from the CPU clock.
//
// The prescaler toggles the tick, since the timer edge-detects it: one
// rising edge every two divisions. TMFREQ reports the rate that gives,
// which is 1 MHz only when CPU_FREQ is a multiple of 2 MHz.
//
// With CPU_FREQ 0, a bare probe's, the division stays legal and TMFREQ
// reads 0; nothing programs the timer there.
module timer_prescaled
    import penumbra_pkg::*;
#(
    parameter logic [31:0] CPU_FREQ = 32'd0
)(
    input  logic        i_clk,
    input  logic        i_rst,

    // ── Sysreg interface ─────────────────────────────────────────
    input  logic [3:0]  i_sys_reg,
    input  logic [31:0] i_sys_wdata,
    input  logic        i_sys_we,
    output logic [31:0] o_sys_rdata,

    output logic        o_irq
);

    localparam int TICK_TARGET_HZ = 1_000_000;
    localparam int PRESCALE_RAW   = (CPU_FREQ + TICK_TARGET_HZ) / (2 * TICK_TARGET_HZ);
    localparam int PRESCALE_DIV   = (PRESCALE_RAW >= 2) ? PRESCALE_RAW : 2;
    localparam int TICK_HZ        = CPU_FREQ / (2 * PRESCALE_DIV);

    typedef logic [$clog2(PRESCALE_DIV)-1:0] prescale_t;
    localparam prescale_t PRESCALE_LAST = prescale_t'(PRESCALE_DIV - 1);

    prescale_t prescale_q;
    logic      tick_q;

    always_ff @(posedge i_clk) begin
        if (i_rst) begin
            prescale_q <= '0;
            tick_q     <= 1'b0;
        end else if (prescale_q == PRESCALE_LAST) begin
            prescale_q <= '0;
            tick_q     <= ~tick_q;
        end else begin
            prescale_q <= prescale_q + 1'b1;
        end
    end

    timer #(
        .TICK_FREQ_HZ (TICK_HZ)
    ) u_timer (
        .i_clk       (i_clk),
        .i_rst       (i_rst),
        .i_tick      (tick_q),
        .i_sys_reg   (i_sys_reg),
        .i_sys_wdata (i_sys_wdata),
        .i_sys_we    (i_sys_we),
        .o_sys_rdata (o_sys_rdata),
        .o_irq       (o_irq)
    );

endmodule
