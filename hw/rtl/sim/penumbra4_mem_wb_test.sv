// Unit-test wrapper for MEM1, MEM2 and WB, for tb_penumbra4_mem_wb.
//
// The three stages are wired as penumbra4_core wires them: each one's pair
// feeds the next, WB's hold passes back through MEM2 and MEM1 to EX, and
// WB's flush clears all three. The testbench plays everything around them:
// EX's register, the MMU's and the L1-D's verdicts on MEM1's launch, the
// L1-D's access, the store buffer, the sysreg devices and the status.
// MEM1's hold, which EX takes, and WB's, which MEM2 takes, come out apart,
// since MEM2 adds its own wait for the store buffer between them.
//
// EX's register is built from a junk input, with the fields the three
// stages read of its Y slot brought out as ports, so an output that moved
// with the junk would show a stage reading a field it has no business
// with. X is always empty, as ID never fills it. The fields no stage has
// reached by EX's register, the byte lanes, the store data and the access
// flag, are zero, as the slot's contract has them. An op's tag rides in
// its imm, which no stage from MEM1 on reads, so the testbench can tell
// which op WB committed.

module penumbra4_mem_wb_test
    import penumbra_pkg::*;
    import penumbra4_pkg::*;
(
    input  logic                      i_clk,
    input  logic                      i_rst,

    // ── EX's register ────────────────────────────────────────────
    input  logic [$bits(pair_t)-1:0]  i_ex_junk,
    input  logic                      i_ex_valid,
    input  logic [31:0]               i_tag,
    input  logic [3:0]                i_op_class,
    input  logic                      i_store,
    input  logic [1:0]                i_size,
    input  logic                      i_sign_extend,
    input  logic                      i_dst_en,
    input  logic                      i_dst_user,
    input  logic [3:0]                i_dst_index,
    input  logic                      i_dst2_en,
    input  logic                      i_dst2_user,
    input  logic [3:0]                i_dst2_index,
    input  logic                      i_writes_flags,
    input  logic [3:0]                i_spr,
    input  logic                      i_irq_enable,
    input  logic [31:0]               i_pc,
    input  logic [3:0]                i_cond,
    input  logic                      i_indirect,
    input  logic [31:0]               i_target,
    input  logic [3:0]                i_sysdev,
    input  logic [3:0]                i_sysreg,
    input  logic                      i_fault_valid,
    input  logic [3:0]                i_fault_vector,
    input  logic [3:0]                i_fault_status_type,
    input  logic [2:0]                i_fault_access,
    input  logic [31:0]               i_a,
    input  logic [31:0]               i_b,
    input  logic [31:0]               i_result,
    input  logic [31:0]               i_result2,
    input  logic [3:0]                i_flags,
    input  logic [31:0]               i_addr,
    output logic                      o_ex_hold,
    output logic                      o_wb_hold,

    // ── MEM1's requests ──────────────────────────────────────────
    output logic                      o_launch,
    output logic [31:0]               o_launch_vaddr,
    output logic                      o_launch_store,
    output logic                      o_sysreg_valid,
    output logic                      o_sysreg_write,
    output logic [3:0]                o_sysreg_dev,
    output logic [3:0]                o_sysreg_reg,
    output logic [31:0]               o_sysreg_wdata,

    // ── The verdicts on MEM1's launch, and the sysreg answer ────
    input  logic [31:0]               i_paddr,
    input  logic                      i_cacheable,
    input  logic [3:0]                i_fault,
    input  logic                      i_hit,
    input  logic [31:0]               i_word,
    input  logic [31:0]               i_sysreg_rdata,
    input  logic                      i_sysreg_unbuilt,

    // ── The access the L1-D carries ──────────────────────────────
    output logic                      o_access_req,
    output logic                      o_access_cacheable,
    output logic [31:0]               o_access_addr,
    output logic                      o_access_we,
    output logic [3:0]                o_access_byte_en,
    output logic [31:0]               o_access_wdata,
    input  logic                      i_access_done,
    input  logic [31:0]               i_access_word,
    input  logic                      i_access_fault,

    // ── The store side ───────────────────────────────────────────
    output logic                      o_store_enq,
    output logic [31:0]               o_store_addr,
    output logic [3:0]                o_store_byte_en,
    output logic [31:0]               o_store_wdata,
    input  logic                      i_store_full,

    // ── The status WB reads ──────────────────────────────────────
    input  logic                      i_supervisor,
    input  logic [31:0]               i_epc,

    // ── WB's effects ─────────────────────────────────────────────
    output logic                      o_committed_x_valid,
    output logic                      o_committed_valid,
    output logic [31:0]               o_committed_tag,
    output logic [31:0]               o_committed_pc,
    output logic                      o_committed_fault_valid,
    output logic [3:0]                o_committed_fault_vector,
    output logic [3:0]                o_committed_fault_status_type,
    output logic [2:0]                o_committed_fault_access,
    output logic [1:0]                o_write_en,
    output logic [1:0][3:0]           o_write_phys,
    output logic [1:0][31:0]          o_write_value,
    output logic                      o_flags_en,
    output logic [3:0]                o_flags,
    output logic                      o_trap,
    output logic [31:0]               o_epc,
    output logic                      o_eret,
    output logic                      o_spr_en,
    output logic [3:0]                o_spr,
    output logic [31:0]               o_spr_value,
    output logic                      o_irq_mask_en,
    output logic                      o_irq_enable,
    output logic                      o_redirect_valid,
    output logic                      o_redirect_to_vector,
    output logic [3:0]                o_redirect_vector,
    output logic [31:0]               o_redirect_target,
    output logic                      o_flush,
    output logic                      o_fault_record_valid,
    output logic [31:0]               o_fault_record_addr,
    output logic [31:0]               o_fault_record_status,
    output logic                      o_deferred_taken,
    output logic [1:0]                o_retire_count,
    output logic                      o_prog_end,

    // i_ex_junk's width, so the testbench drives no bit past it.
    output logic [31:0]               o_pair_bits
);

    function automatic reg_ref_t ref_of(logic en, logic user, logic [3:0] index);
        reg_ref_t ref_;
        ref_.en    = en;
        ref_.user  = user;
        ref_.index = index;
        return ref_;
    endfunction

    pair_t ex_pair;

    always_comb begin
        ex_pair                        = i_ex_junk;
        ex_pair.x.valid                = 1'b0;
        ex_pair.y.valid                = i_ex_valid;
        ex_pair.y.op.imm               = i_tag;
        ex_pair.y.op.op_class          = op_class_e'(i_op_class);
        ex_pair.y.op.store             = i_store;
        ex_pair.y.op.size              = i_size;
        ex_pair.y.op.sign_extend       = i_sign_extend;
        ex_pair.y.op.dst               = ref_of(i_dst_en, i_dst_user, i_dst_index);
        ex_pair.y.op.dst2              = ref_of(i_dst2_en, i_dst2_user, i_dst2_index);
        ex_pair.y.op.writes_flags      = i_writes_flags;
        ex_pair.y.op.spr               = i_spr;
        ex_pair.y.op.irq_enable        = i_irq_enable;
        ex_pair.y.op.pc                = i_pc;
        ex_pair.y.op.cond              = i_cond;
        ex_pair.y.op.indirect          = i_indirect;
        ex_pair.y.op.target            = i_target;
        ex_pair.y.op.sysdev            = i_sysdev;
        ex_pair.y.op.sysreg            = i_sysreg;
        ex_pair.y.op.fault.valid       = i_fault_valid;
        ex_pair.y.op.fault.vector      = i_fault_vector;
        ex_pair.y.op.fault.status_type = i_fault_status_type;
        ex_pair.y.op.fault.access      = i_fault_access;
        ex_pair.y.a                    = i_a;
        ex_pair.y.b                    = i_b;
        ex_pair.y.result               = i_result;
        ex_pair.y.result2              = i_result2;
        ex_pair.y.flags                = flags_t'(i_flags);
        ex_pair.y.addr                 = i_addr;
        ex_pair.y.byte_en              = '0;
        ex_pair.y.wdata                = '0;
        ex_pair.y.access_pending       = 1'b0;
    end

    logic          mem1_hold, mem2_hold, wb_hold;
    logic          flush;
    pair_t         mem1_pair, mem2_pair, committed;
    sysreg_req_t   sysreg_req;
    sysreg_rsp_t   sysreg_rsp;
    uncore_req_t   access;
    store_t        store;
    reg_write_t [1:0] reg_write;
    status_write_t status_write;
    wb_redirect_t  redirect;
    fault_record_t fault_record;

    assign sysreg_rsp.rdata   = i_sysreg_rdata;
    assign sysreg_rsp.unbuilt = i_sysreg_unbuilt;

    penumbra4_stage_mem1 u_mem1 (
        .i_clk          (i_clk),
        .i_rst          (i_rst),
        .i_pair         (ex_pair),
        .i_flush        (flush),
        .i_hold         (mem2_hold),
        .o_hold         (mem1_hold),
        .o_launch       (o_launch),
        .o_launch_vaddr (o_launch_vaddr),
        .o_launch_store (o_launch_store),
        .o_sysreg       (sysreg_req),
        .o_pair         (mem1_pair)
    );

    penumbra4_stage_mem2 u_mem2 (
        .i_clk          (i_clk),
        .i_rst          (i_rst),
        .i_pair         (mem1_pair),
        .i_flush        (flush),
        .i_hold         (wb_hold),
        .o_hold         (mem2_hold),
        .i_paddr        (i_paddr),
        .i_cacheable    (i_cacheable),
        .i_fault        (i_fault),
        .i_hit          (i_hit),
        .i_word         (i_word),
        .o_store_enq    (o_store_enq),
        .o_store        (store),
        .i_store_full   (i_store_full),
        .o_access_req   (o_access_req),
        .o_access       (access),
        .i_access_done  (i_access_done),
        .i_access_word  (i_access_word),
        .i_access_fault (i_access_fault),
        .i_sysreg       (sysreg_rsp),
        .o_pair         (mem2_pair)
    );

    penumbra4_stage_wb u_wb (
        .i_clk            (i_clk),
        .i_rst            (i_rst),
        .i_pair           (mem2_pair),
        .i_supervisor     (i_supervisor),
        .i_epc            (i_epc),
        .o_hold           (wb_hold),
        .o_committed      (committed),
        .o_reg_write      (reg_write),
        .o_status_write   (status_write),
        .o_redirect       (redirect),
        .o_flush          (flush),
        .o_fault_record   (fault_record),
        .o_deferred_taken (o_deferred_taken),
        .o_retire_count   (o_retire_count),
        .o_prog_end       (o_prog_end)
    );

    assign o_ex_hold          = mem1_hold;
    assign o_wb_hold          = wb_hold;

    assign o_sysreg_valid     = sysreg_req.valid;
    assign o_sysreg_write     = sysreg_req.write;
    assign o_sysreg_dev       = sysreg_req.dev;
    assign o_sysreg_reg       = sysreg_req.sysreg;
    assign o_sysreg_wdata     = sysreg_req.wdata;

    assign o_access_cacheable = access.cacheable;
    assign o_access_addr      = access.addr;
    assign o_access_we        = access.we;
    assign o_access_byte_en   = access.byte_en;
    assign o_access_wdata     = access.wdata;

    assign o_store_addr       = store.addr;
    assign o_store_byte_en    = store.byte_en;
    assign o_store_wdata      = store.wdata;

    always_comb begin
        o_committed_x_valid           = committed.x.valid;
        o_committed_valid             = committed.y.valid;
        o_committed_tag               = committed.y.op.imm;
        o_committed_pc                = committed.y.op.pc;
        o_committed_fault_valid       = committed.y.op.fault.valid;
        o_committed_fault_vector      = committed.y.op.fault.vector;
        o_committed_fault_status_type = committed.y.op.fault.status_type;
        o_committed_fault_access      = committed.y.op.fault.access;
        for (int p = 0; p < 2; p++) begin
            o_write_en[p]    = reg_write[p].en;
            o_write_phys[p]  = reg_write[p].phys;
            o_write_value[p] = reg_write[p].value;
        end
        o_flags_en           = status_write.flags_en;
        o_flags              = status_write.flags;
        o_trap               = status_write.trap;
        o_epc                = status_write.epc;
        o_eret               = status_write.eret;
        o_spr_en             = status_write.spr_en;
        o_spr                = status_write.spr;
        o_spr_value          = status_write.spr_value;
        o_irq_mask_en        = status_write.irq_mask_en;
        o_irq_enable         = status_write.irq_enable;
        o_redirect_valid     = redirect.valid;
        o_redirect_to_vector = redirect.to_vector;
        o_redirect_vector    = redirect.vector;
        o_redirect_target    = redirect.target;
    end

    assign o_flush               = flush;
    assign o_fault_record_valid  = fault_record.valid;
    assign o_fault_record_addr   = fault_record.addr;
    assign o_fault_record_status = fault_record.status;
    assign o_pair_bits = $bits(pair_t);

    logic unused;
    assign unused = ^{committed.x, committed.y, committed.older};

endmodule
