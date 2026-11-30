// penumbra4_pkg -- Penumbra/4 (gen4) core-internal types.
//
// The payloads that cross gen4's stages (doc/internals/penumbra4/
// structure.md, "Payloads"): an op, the slot that carries it through a
// stage, and the pair of slots every stage register holds, with the
// encodings inside them. They describe gen4's microarchitecture, not the
// ISA, whose layouts and constants are penumbra_pkg's.
//
// Decode runs in IF2, so the fetch queue holds ops: an instruction enters
// it as an op of one, whether the fuser joins ops ahead of the queue or
// behind it.
/* verilator lint_off UNUSEDPARAM */
package penumbra4_pkg;
    import penumbra_pkg::*;

    // ── Architectural and physical registers ────────────────────
    // A reference names an architectural register, the ISA's R0 to R15; a
    // physical register is one the register file holds. R14 is two
    // physical registers, USP and SSP. R15 is the PC and none at all, so
    // SSP takes its number; a read of R15 takes the op's own PC where its
    // operand is captured.
    //
    // Which physical register R14 names is SR.S as the status holds it,
    // which only WB writes. Every op in flight was issued under that bit:
    // only a trap's entry and ERET change it, and the flush that clears
    // every op behind them takes effect at the same edge as their SR. So a
    // reference maps to its physical register by the one bit wherever it is
    // read or written.
    typedef logic [3:0] phys_reg_t;

    localparam phys_reg_t PHYS_USP = REG_SP;
    localparam phys_reg_t PHYS_SSP = REG_PC;

    typedef struct packed {
        logic       en;
        logic       user;     // R14 names USP in either mode: RDSPR USP, WRSPR USP
        reg_index_t index;
    } reg_ref_t;

    // en says whether an op uses the reference, not which register it is.
    /* verilator lint_off UNUSEDSIGNAL */
    function automatic phys_reg_t phys_reg_of(reg_ref_t ref_, logic supervisor);
        if (ref_.index == REG_SP && supervisor && !ref_.user) begin
            return PHYS_SSP;
        end
        return ref_.index;
    endfunction
    /* verilator lint_on UNUSEDSIGNAL */

    // ── The ALU's function ──────────────────────────────────────
    // In Format R's op[3:0] order over its single-cycle region, so decode
    // takes an R-format ALU op's function straight from the instruction.
    // MOV, LLI and LLIS pass the second operand; LUI is an OR with the
    // immediate already at bit 16.
    typedef enum logic [3:0] {
        ALU_ADD,
        ALU_SUB,
        ALU_AND,
        ALU_OR,
        ALU_XOR,
        ALU_SHL,
        ALU_SHR,
        ALU_SAR,
        ALU_PASS,
        ALU_NOT,
        ALU_ADC,
        ALU_SBC
    } alu_fn_e;

    // ── An op's class ───────────────────────────────────────────
    // A class groups the ops ID pairs alike and the stages route
    // alike. What only one stage tells apart within a class, a load from
    // a store or a direct transfer from an indirect one, is a field of
    // the op.
    typedef enum logic [3:0] {
        OPC_ALU,
        OPC_MEM,
        OPC_BRANCH,
        OPC_FUNIT,
        OPC_RDSPR,
        OPC_WRSPR,
        OPC_RDSYS,
        OPC_WRSYS,
        OPC_IRQ_MASK,
        OPC_ERET,
        OPC_TRAP
    } op_class_e;

    // ── A prediction ────────────────────────────────────────────
    // What fetch did after an instruction: went on to the next word, or
    // to a predicted target. EX's resolve checks it against where the op
    // goes. A direct transfer predicted taken is predicted to its own
    // target: the front end checks a predicted direct target against the
    // instruction's before the op is queued. Resolve checks a direct
    // transfer's direction alone, so a wrong direct target that reached it
    // would run the wrong path unnoticed.
    typedef struct packed {
        logic   taken;
        vaddr_t target;       // where fetch went, when taken
    } prediction_t;

    // ── A fault ─────────────────────────────────────────────────
    // A fault or trap an op takes at WB. The stage that finds one sets
    // it only while none is set: one an earlier stage found belongs to an
    // earlier part of the op, or keeps it from running at all.
    //
    // status_type and access are what the MMU's FAULT_STATUS records as
    // the trap is taken, its TYPE and its R, W and X bits
    // (doc/system/mmu.md). A trap with no faulting address carries
    // FAULT_NONE, which leaves the MMU's fault registers as they are.
    typedef struct packed {
        logic        valid;
        vector_t     vector;
        fault_type_t status_type;  // FAULT_STATUS's TYPE
        access_t     access;       // the fetch, a load or a store
    } fault_t;

    // ── An op ───────────────────────────────────────────────────
    // What ID puts in a slot: one instruction, two the fuser joined, or
    // the op ID makes for an interrupt or a deferred bus fault. pc is
    // its first instruction's.
    typedef struct packed {
        op_class_e     op_class;
        alu_fn_e       alu_fn;
        reg_ref_t      src_a;
        reg_ref_t      src_b;        // a store's data among them
        logic          b_is_imm;     // the ALU takes imm as its second operand, not src_b
        word_t         imm;          // extended and placed as the op uses it
        reg_ref_t      dst;
        reg_ref_t      dst2;         // MUL's high half, DIV's remainder
        logic          reads_flags;
        logic          writes_flags;
        cond_t         cond;         // a branch's
        logic          indirect;     // JMP, JALR: the target is src_a's value, not target
        vaddr_t        target;       // a direct transfer's
        logic          store;        // an access's: a store, else a load
        mem_size_t     size;
        logic          sign_extend;
        logic [4:0]    funit_op;     // a peer unit's Format R op, which names the unit and its operation
        sysdev_t       sysdev;
        sysreg_index_t sysreg;
        spr_index_t    spr;
        logic          irq_enable;   // OPC_IRQ_MASK's: EI, else DI
        logic          privileged;   // ID faults it in user mode
        vaddr_t        pc;
        prediction_t   prediction;
        fault_t        fault;
    } op_t;

    // An op that does nothing but take its fault: decode's for an
    // instruction that only traps, and ID's for a deferred bus fault.
    function automatic op_t trap_op(fault_t fault, vaddr_t pc, prediction_t prediction);
        op_t trap;
        trap            = '0;
        trap.op_class   = OPC_TRAP;
        trap.alu_fn     = ALU_PASS;
        trap.fault      = fault;
        trap.pc         = pc;
        trap.prediction = prediction;
        return trap;
    endfunction

    // ── A slot ──────────────────────────────────────────────────
    // An op in a stage and what the stages so far have computed for it.
    // Every stage register holds this one type, so a field means one thing
    // from ID to WB; a field no stage has reached yet is zero, and
    // synthesis drops the flops nothing reads.
    typedef struct packed {
        logic       valid;
        op_t        op;
        word_t      a;              // src_a's value, or the PC for R15
        word_t      b;              // src_b's value
        word_t      result;         // what dst takes: an ALU result, a link, a loaded word, a system read
        word_t      result2;        // what dst2 takes
        flags_t     flags;
        vaddr_t     addr;           // the access's address, from EX; a deferred bus fault's, from ID
        logic [3:0] byte_en;        // the access's byte lanes, from MEM1
        word_t      wdata;          // a store's data, each byte in its lane, from MEM1
        logic       access_pending; // MEM2 handed the access to the L1-D; WB waits for its done
    } slot_t;

    // ── A pair ──────────────────────────────────────────────────
    // What every stage register holds; a stage takes or holds both slots
    // at once. X and Y share the slot type, and the fields only Y's ops
    // use stay constant in X, where synthesis drops them.
    typedef enum logic {
        SLOT_X,
        SLOT_Y
    } slot_e;

    typedef struct packed {
        slot_t x;
        slot_t y;
        slot_e older;         // meaningful when both slots hold an op
    } pair_t;

    // ── A register write ────────────────────────────────────────
    // What WB gives the register file through each write port.
    typedef struct packed {
        logic      en;
        phys_reg_t phys;
        word_t     value;
    } reg_write_t;

    // ── Redirects ───────────────────────────────────────────────
    typedef struct packed {
        logic   valid;
        vaddr_t target;
    } redirect_t;

    // WB's redirect: to a target, or to the handler whose vector it names,
    // which IF1 reads before it fetches.
    typedef struct packed {
        logic    valid;
        logic    to_vector;
        vector_t vector;
        vaddr_t  target;
    } wb_redirect_t;

    // ── Lines ───────────────────────────────────────────────────
    // 16 bytes at a 16-byte-aligned address, the unit every cache level
    // and the core-to-uncore port move. Word k holds the bytes at the
    // line's address plus 4k.
    localparam int LINE_WORDS = 4;

    typedef logic [$clog2(LINE_WORDS)-1:0]   line_word_t;
    typedef logic [$clog2(LINE_WORDS+1)-1:0] line_count_t;  // 0 to LINE_WORDS words
    typedef word_t [LINE_WORDS-1:0]          line_t;

    /* verilator lint_off UNUSEDSIGNAL */
    function automatic line_word_t line_word_of(vaddr_t addr);
        return addr[2 +: $clog2(LINE_WORDS)];
    endfunction
    /* verilator lint_on UNUSEDSIGNAL */

    // ── The front end ───────────────────────────────────────────
    // A fetch in IF2. from_access says the L1-I's last access answers it,
    // in place of its lookup's verdict.
    typedef struct packed {
        logic   valid;
        vaddr_t pc;
        logic   from_access;
    } fetch_slot_t;

    // IF2 asking IF1 to fetch pc again: the fetch it had no word for,
    // once the access it requested is done, or the rest of a line a word
    // read left.
    typedef struct packed {
        logic   valid;
        vaddr_t pc;
        logic   from_access;
    } relaunch_t;

    // ── WB's effects on the status ──────────────────────────────
    typedef struct packed {
        logic       flags_en;
        flags_t     flags;
        logic       trap;          // entry: EPC takes epc, ESR the SR; S set, I clear
        vaddr_t     epc;
        logic       eret;          // the SR takes ESR's image
        logic       spr_en;        // WRSPR of EPC, ESR or a scratch register
        spr_index_t spr;
        word_t      spr_value;
        logic       irq_mask_en;   // EI or DI
        logic       irq_enable;
    } status_write_t;

    // ── WB's effect on the MMU's fault registers ────────────────
    // A trap that carries an address: FAULT_ADDR takes addr, and
    // FAULT_STATUS takes status, composed from the fault's type and access
    // and the mode the op ran in (doc/system/mmu.md, "FAULT_STATUS
    // Layout").
    typedef struct packed {
        logic   valid;
        vaddr_t addr;
        word_t  status;
    } fault_record_t;

    // ── A system register access ────────────────────────────────
    // What MEM1 asks of the machine's sysreg devices as an RDSYS or a
    // WRSYS leaves: a read, or with write, a write of wdata.
    typedef struct packed {
        logic          valid;
        logic          write;
        sysdev_t       dev;
        sysreg_index_t sysreg;
        word_t         wdata;
    } sysreg_req_t;

    // The machine's answer, held from the cycle after a request until the
    // next: the register's value, or that the device is one the machine
    // has not built yet.
    typedef struct packed {
        word_t rdata;
        logic  unbuilt;
    } sysreg_rsp_t;

    // ── The core-to-uncore port ─────────────────────────────────
    // A requester's request (doc/internals/penumbra3/uncore-port.md): a
    // line read when cacheable, else a word read or, with we, a word
    // write.
    typedef struct packed {
        logic       cacheable;
        paddr_t     addr;
        logic       we;
        logic [3:0] byte_en;
        word_t      wdata;
    } uncore_req_t;

    // A cacheable store on the store side (doc/internals/penumbra3/
    // uncore-port.md, "The store side"): its physical byte address, its
    // byte lanes, and its data, each byte in its lane.
    typedef struct packed {
        paddr_t     addr;
        logic [3:0] byte_en;
        word_t      wdata;
    } store_t;

    // A deferred bus fault the uncore holds until its trap is taken: the
    // faulted write's physical address (doc/system/architecture.md,
    // "Deferred Bus Faults").
    typedef struct packed {
        logic   valid;
        paddr_t addr;
    } deferred_fault_t;

    /* verilator lint_off UNUSEDSIGNAL */
    function automatic logic is_line_read(uncore_req_t req);
        return req.cacheable && !req.we;
    endfunction
    /* verilator lint_on UNUSEDSIGNAL */

endpackage
/* verilator lint_on UNUSEDPARAM */
