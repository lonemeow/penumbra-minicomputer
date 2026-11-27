// Verilator testbench for penumbra4_decode, through penumbra4_decode_test.
//
// Decode's contract, from its header and the ISA: every legal encoding
// becomes the op the encoding tables (doc/system/instruction-encoding.md)
// and the instruction properties (doc/system/instruction-set.md) describe.
// A destination of R0 is no write and a source of R0 no read; a source of
// R15 keeps its reference. A form no legal instruction takes, R15 as a
// destination among them, is a trap op with VEC_ILLEGAL, and a faulted
// fetch decodes to its fault alone. Every op carries its PC and its
// prediction through unchanged.
//
// The reference model decodes from those tables, not from the RTL's
// structure. What it checks of an op is what the op's consumers may
// read: the class, the register references (an index only where the
// reference is enabled), the flag reads and writes, the privilege bit,
// the PC, the prediction and the fault, then the fields the package says
// belong to the op's class. A field outside that set is one no consumer
// reads, so the model leaves it free.
//
// Format R is swept exhaustively over its op, registers, F bit and the
// [15:8] fields its system ops read, with junk in [7:0]. Formats L, M and
// B sweep every opcode and register field against immediates drawn from
// edges and random values, with junk in their spare bits. A last pass
// decodes random words behind random fetch faults. Every evaluation
// drives a random prediction, and junk in the fetch fault's fields
// whenever the fault is not valid.

#include <cstdint>
#include <cstdio>
#include "Vpenumbra4_decode_test.h"

// penumbra4_pkg's op_class_e and alu_fn_e, in their order.
enum OpClass { OPC_ALU, OPC_MEM, OPC_BRANCH, OPC_FUNIT, OPC_RDSPR, OPC_WRSPR,
               OPC_RDSYS, OPC_WRSYS, OPC_IRQ_MASK, OPC_ERET, OPC_TRAP,
               OP_CLASSES };
enum AluFn { ALU_ADD, ALU_SUB, ALU_AND, ALU_OR, ALU_XOR, ALU_SHL, ALU_SHR,
             ALU_SAR, ALU_PASS, ALU_NOT, ALU_ADC, ALU_SBC };

static const char* const CLASS_NAMES[OP_CLASSES] = {
    "ALU", "MEM", "BRANCH", "FUNIT", "RDSPR", "WRSPR", "RDSYS", "WRSYS",
    "IRQ_MASK", "ERET", "TRAP"
};

// Format R opcodes (instruction-encoding.md, "Format R opcodes").
enum { OP_R_ADD = 0x00, OP_R_SUB, OP_R_AND, OP_R_OR, OP_R_XOR, OP_R_SHL,
       OP_R_SHR, OP_R_SAR, OP_R_MOV, OP_R_NOT, OP_R_ADC, OP_R_SBC,
       OP_R_MUL = 0x10, OP_R_MULU, OP_R_DIV, OP_R_DIVU,
       OP_R_WRSYS = 0x17, OP_R_RDSYS, OP_R_SYSCALL, OP_R_BREAK, OP_R_ERET,
       OP_R_EI, OP_R_DI, OP_R_WRSPR, OP_R_RDSPR };

// Format L opcodes (instruction-encoding.md, "Format L opcodes").
enum { OP_L_LLI, OP_L_LLIS, OP_L_LUI, OP_L_ADDI, OP_L_SUBI, OP_L_CMPI,
       OP_L_ANDI, OP_L_TESTI, OP_L_SHLI, OP_L_SHRI, OP_L_SARI, OP_L_JMP,
       OP_L_JALR };

// penumbra_pkg's constants the model names.
static const int REG_LR = 13, REG_SP = 14, REG_PC = 15;
static const int SPR_USP = 2, SPR_SR = 3, SPR_SCR3 = 7;
static const int VEC_SYSCALL = 5, VEC_BREAK = 6, VEC_ILLEGAL = 7;
static const int FAULT_NONE = 0;
static const int COND_AL = 0x0, COND_BL = 0xF;
static const int SZ_BYTE = 0, SZ_HALF = 1, SZ_WORD = 2;

static long errors = 0, tests = 0;

// xorshift32: deterministic across platforms.
struct Rng {
    uint32_t s = 0xDEC0DEu;
    uint32_t next() { s ^= s << 13; s ^= s >> 17; s ^= s << 5; return s; }
};

// ── The op, as the model and the wrapper both describe it ──────────────────

struct Ref {
    bool en, user;
    int  index;
};

struct Fault {
    bool valid;
    int  vector, status_type, access;
};

struct Op {
    int      op_class, alu_fn;
    Ref      src_a, src_b, dst, dst2;
    bool     b_is_imm;
    uint32_t imm;
    bool     reads_flags, writes_flags;
    int      cond;
    bool     indirect;
    uint32_t target;
    bool     store;
    int      size;
    bool     sign_extend;
    int      funit_op, sysdev, sysreg, spr;
    bool     irq_enable, privileged;
    uint32_t pc;
    bool     pred_taken;
    uint32_t pred_target;
    Fault    fault;
};

// What fetch hands decode.
struct Fetch {
    uint32_t insn, pc;
    bool     pred_taken;
    uint32_t pred_target;
    Fault    fault;
};

// ── The reference model ────────────────────────────────────────────────────

static uint32_t bits(uint32_t w, int hi, int lo) {
    return (w >> lo) & ((1u << (hi - lo + 1)) - 1u);
}

static uint32_t sext16(uint32_t v) {
    return (v & 0x8000u) ? (v | 0xFFFF0000u) : v;
}

static const Ref NO_REF  = {false, false, 0};
static const Ref USP_REF = {true, true, REG_SP};   // RDSPR USP, WRSPR USP

// A register field as a reference: R0 is no reference at all.
static Ref reg(int index) {
    return {index != 0, false, index};
}

// An op that reads and writes nothing, carrying what every op carries.
static Op blank(const Fetch& f) {
    Op op{};
    op.pc          = f.pc;
    op.pred_taken  = f.pred_taken;
    op.pred_target = f.pred_target;
    return op;
}

static Op trap(const Fetch& f, int vector) {
    Op op       = blank(f);
    op.op_class = OPC_TRAP;
    op.fault    = {true, vector, FAULT_NONE, 0};
    return op;
}

// The ALU function of each op in Format R's single-cycle region.
static const int R_ALU_FN[OP_R_SBC + 1] = {
    ALU_ADD, ALU_SUB, ALU_AND, ALU_OR, ALU_XOR, ALU_SHL, ALU_SHR, ALU_SAR,
    ALU_PASS /* MOV */, ALU_NOT, ALU_ADC, ALU_SBC
};

static Op decode_r(const Fetch& f) {
    const uint32_t w = f.insn;
    const int  op         = bits(w, 29, 25);
    const int  rd         = bits(w, 24, 21);
    const int  rs         = bits(w, 20, 17);
    const bool flags_only = bits(w, 16, 16);
    const int  field_hi   = bits(w, 15, 12);  // Rdh, the SPR, the device
    const int  field_lo   = bits(w, 11, 8);   // the device's register
    Op o = blank(f);

    if (op <= OP_R_SBC) {
        // MOV and NOT take Rs alone; F keeps the flags and drops the write.
        o.op_class     = OPC_ALU;
        o.alu_fn       = R_ALU_FN[op];
        o.src_a        = (op == OP_R_MOV || op == OP_R_NOT) ? NO_REF : reg(rd);
        o.src_b        = reg(rs);
        o.dst          = flags_only ? NO_REF : reg(rd);
        o.writes_flags = (op != OP_R_MOV);
        o.reads_flags  = (op == OP_R_ADC || op == OP_R_SBC);
        return o;
    }

    switch (op) {
        case OP_R_MUL: case OP_R_MULU: case OP_R_DIV: case OP_R_DIVU:
            o.op_class     = OPC_FUNIT;
            o.funit_op     = op;
            o.src_a        = reg(rd);
            o.src_b        = reg(rs);
            o.dst          = reg(rd);
            o.dst2         = reg(field_hi);
            o.writes_flags = true;   // NZ of Rd; C, V cleared
            return o;
        case OP_R_WRSYS:
            o.op_class   = OPC_WRSYS;
            o.src_b      = reg(rd);
            o.sysdev     = field_hi;
            o.sysreg     = field_lo;
            o.privileged = true;
            return o;
        case OP_R_RDSYS:
            o.op_class   = OPC_RDSYS;
            o.dst        = reg(rd);
            o.sysdev     = field_hi;
            o.sysreg     = field_lo;
            o.privileged = true;
            return o;
        case OP_R_SYSCALL:
            return trap(f, VEC_SYSCALL);
        case OP_R_BREAK:
            return trap(f, VEC_BREAK);
        case OP_R_ERET:
            o.op_class     = OPC_ERET;
            o.writes_flags = true;   // all of SR, from ESR
            o.privileged   = true;
            return o;
        case OP_R_EI: case OP_R_DI:
            o.op_class   = OPC_IRQ_MASK;
            o.irq_enable = (op == OP_R_EI);
            o.privileged = true;
            return o;
        case OP_R_WRSPR:
            // There is no direct SR write: WRSPR SR is reserved.
            if (field_hi == SPR_SR || field_hi > SPR_SCR3) return trap(f, VEC_ILLEGAL);
            o.op_class   = OPC_WRSPR;
            o.spr        = field_hi;
            o.src_b      = reg(rd);
            o.privileged = true;
            if (field_hi == SPR_USP) o.dst = USP_REF;
            return o;
        case OP_R_RDSPR:
            if (field_hi > SPR_SCR3) return trap(f, VEC_ILLEGAL);
            o.op_class   = OPC_RDSPR;
            o.spr        = field_hi;
            o.dst        = reg(rd);
            o.privileged = true;
            if (field_hi == SPR_USP) o.src_a = USP_REF;
            if (field_hi == SPR_SR)  o.reads_flags = true;
            return o;
        default:
            return trap(f, VEC_ILLEGAL);   // the reserved slots of both regions
    }
}

static Op decode_l(const Fetch& f) {
    const uint32_t w     = f.insn;
    const int      op    = bits(w, 29, 26);
    const int      rd    = bits(w, 25, 22);
    const uint32_t imm16 = bits(w, 15, 0);
    Op o = blank(f);
    o.op_class = OPC_ALU;
    o.b_is_imm = true;
    o.imm      = imm16;

    switch (op) {
        case OP_L_LLI:
            o.alu_fn = ALU_PASS;
            o.dst    = reg(rd);
            return o;
        case OP_L_LLIS:
            o.alu_fn = ALU_PASS;
            o.imm    = sext16(imm16);
            o.dst    = reg(rd);
            return o;
        case OP_L_LUI:
            // Rd = Rd | imm16 << 16.
            o.alu_fn = ALU_OR;
            o.imm    = imm16 << 16;
            o.src_a  = reg(rd);
            o.dst    = reg(rd);
            return o;
        case OP_L_ADDI: case OP_L_SUBI: case OP_L_ANDI:
        case OP_L_SHLI: case OP_L_SHRI: case OP_L_SARI:
            o.alu_fn = op == OP_L_ADDI ? ALU_ADD : op == OP_L_SUBI ? ALU_SUB
                     : op == OP_L_ANDI ? ALU_AND : op == OP_L_SHLI ? ALU_SHL
                     : op == OP_L_SHRI ? ALU_SHR : ALU_SAR;
            if (op == OP_L_SHLI || op == OP_L_SHRI || op == OP_L_SARI)
                o.imm = imm16 & 0x1Fu;   // the amount is imm[4:0]
            o.src_a        = reg(rd);
            o.dst          = reg(rd);
            o.writes_flags = true;
            return o;
        case OP_L_CMPI: case OP_L_TESTI:
            o.alu_fn       = op == OP_L_CMPI ? ALU_SUB : ALU_AND;
            o.src_a        = reg(rd);
            o.writes_flags = true;
            return o;
        case OP_L_JMP: case OP_L_JALR:
            // The target is Rd's value, read before JALR writes R13.
            o          = blank(f);
            o.op_class = OPC_BRANCH;
            o.indirect = true;
            o.src_a    = reg(rd);
            if (op == OP_L_JALR) o.dst = reg(REG_LR);
            return o;
        default:
            return trap(f, VEC_ILLEGAL);
    }
}

static Op decode_m(const Fetch& f) {
    Op o = blank(f);
    o.op_class = OPC_MEM;
    o.store = !bits(f.insn, 29, 29);
    switch (bits(f.insn, 28, 27)) {
        case 0b00:
            o.size = SZ_BYTE;
            break;
        case 0b01:
            o.size = SZ_HALF;
            break;
        case 0b10:
            o.size = SZ_WORD;
            break;
        default:
            return trap(f, VEC_ILLEGAL);
    }
    o.alu_fn = ALU_ADD;
    o.src_a = reg(bits(f.insn, 21, 18));
    o.b_is_imm = true;
    o.sign_extend = bits(f.insn, 26, 26);
    o.imm = sext16(bits(f.insn, 17, 2));
    if (!o.store) {
        o.dst = reg(bits(f.insn, 25, 22));
    } else {
        o.src_b = reg(bits(f.insn, 25, 22));
    }
    return o;
}

static Op decode_b(const Fetch& f) {
    const uint32_t w     = f.insn;
    const int      cond  = bits(w, 29, 26);
    const uint32_t off22 = bits(w, 25, 4);
    const uint32_t words = (off22 & 0x200000u) ? (off22 | 0xFFC00000u) : off22;
    Op o = blank(f);
    o.op_class    = OPC_BRANCH;
    o.cond        = cond;
    o.target      = f.pc + words * 4u;   // from the branch itself, wrapping
    o.reads_flags = (cond != COND_AL && cond != COND_BL);
    if (cond == COND_BL) o.dst = reg(REG_LR);
    return o;
}

static Op ref_decode(const Fetch& f) {
    if (f.fault.valid) {
        Op o       = blank(f);
        o.op_class = OPC_TRAP;
        o.fault    = f.fault;
        return o;
    }
    Op o;
    switch (bits(f.insn, 31, 30)) {
        case 0:  o = decode_r(f); break;
        case 1:  o = decode_l(f); break;
        case 2:  o = decode_m(f); break;
        default: o = decode_b(f); break;
    }
    // Naming R15 as a destination is an invalid encoding, not a PC write.
    if ((o.dst.en && !o.dst.user && o.dst.index == REG_PC)
     || (o.dst2.en && o.dst2.index == REG_PC)) {
        return trap(f, VEC_ILLEGAL);
    }
    return o;
}

// ── Naming a word for a failure report ─────────────────────────────────────
//
// A failing word is printed as its format, the mnemonic the encoding
// tables give it and its raw fields under the tables' names. The fields
// are cut straight from the word, not taken from the model, so a model
// that misreads a field still shows what the word holds.

// Mnemonics by opcode; null where the tables list none.
static const char* const R_NAMES[32] = {
    "ADD",   "SUB",     "AND",   "OR",   "XOR",  "SHL", "SHR",   "SAR",
    "MOV",   "NOT",     "ADC",   "SBC",  nullptr, nullptr, nullptr, nullptr,
    "MUL",   "MULU",    "DIV",   "DIVU", nullptr, nullptr, nullptr, "WRSYS",
    "RDSYS", "SYSCALL", "BREAK", "ERET", "EI",   "DI",  "WRSPR", "RDSPR"
};
static const char* const L_NAMES[16] = {
    "LLI",  "LLIS", "LUI",  "ADDI", "SUBI", "CMPI", "ANDI", "TESTI",
    "SHLI", "SHRI", "SARI", "JMP",  "JALR", nullptr, nullptr, nullptr
};
static const char* const COND_NAMES[16] = {
    "B",   "BEQ", "BNE", "BCS", "BCC", "BMI", "BPL", "BVS",
    "BVC", "BHI", "BLS", "BGE", "BLT", "BGT", "BLE", "BL"
};
// By L, sz and SE: SE is ignored for stores and word loads.
static const char* const M_NAMES[2][4][2] = {
    {{"STB", "STB"},   {"STH", "STH"},   {"STW", "STW"}, {nullptr, nullptr}},
    {{"LDB", "LDBS"},  {"LDH", "LDHS"},  {"LDW", "LDW"}, {nullptr, nullptr}},
};

static void describe(char* out, size_t n, uint32_t w) {
    const char* name;
    switch (bits(w, 31, 30)) {
        case 0:
            name = R_NAMES[bits(w, 29, 25)];
            snprintf(out, n, "R %s  op=0x%02x Rd=R%u Rs=R%u F=%u [15:12]=0x%x [11:8]=0x%x",
                     name ? name : "(unlisted)", bits(w, 29, 25), bits(w, 24, 21),
                     bits(w, 20, 17), bits(w, 16, 16), bits(w, 15, 12), bits(w, 11, 8));
            break;
        case 1:
            name = L_NAMES[bits(w, 29, 26)];
            snprintf(out, n, "L %s  op=0x%x Rd=R%u spare=0x%02x imm16=0x%04x",
                     name ? name : "(unlisted)", bits(w, 29, 26), bits(w, 25, 22),
                     bits(w, 21, 16), bits(w, 15, 0));
            break;
        case 2:
            name = M_NAMES[bits(w, 29, 29)][bits(w, 28, 27)][bits(w, 26, 26)];
            snprintf(out, n, "M %s  L=%u sz=%u SE=%u Rd=R%u Rb=R%u offset16=0x%04x (%d) sp=%u",
                     name ? name : "(unlisted)", bits(w, 29, 29), bits(w, 28, 27),
                     bits(w, 26, 26), bits(w, 25, 22), bits(w, 21, 18), bits(w, 17, 2),
                     (int)(int16_t)bits(w, 17, 2), bits(w, 1, 0));
            break;
        default:
            snprintf(out, n, "B %s  cond=0x%x offset22=0x%06x (%d words) sp=0x%x",
                     COND_NAMES[bits(w, 29, 26)], bits(w, 29, 26), bits(w, 25, 4),
                     (int)(bits(w, 25, 4) << 10) >> 10, bits(w, 3, 0));
            break;
    }
}

// ── Comparing what decode made with the model ──────────────────────────────

struct Diff {
    char text[1024];
    int  len   = 0;
    int  count = 0;

    void check(const char* name, uint64_t got, uint64_t want) {
        if (got == want) return;
        count++;
        if (len < (int)sizeof(text) - 80)
            len += snprintf(text + len, sizeof(text) - len, "%s%s: rtl 0x%llx, model 0x%llx",
                            len ? "; " : "", name,
                            (unsigned long long)got, (unsigned long long)want);
    }

    // An index or a bank is read only where the reference is enabled.
    void ref(const char* name, const Ref& got, const Ref& want) {
        char field[32];
        snprintf(field, sizeof(field), "%s.en", name);
        check(field, got.en, want.en);
        if (!want.en) return;
        snprintf(field, sizeof(field), "%s.user", name);
        check(field, got.user, want.user);
        snprintf(field, sizeof(field), "%s.index", name);
        check(field, got.index, want.index);
    }
};

static void compare(Diff& d, const Op& got, const Op& want) {
    d.check("op_class", got.op_class, want.op_class);
    d.ref("src_a", got.src_a, want.src_a);
    d.ref("src_b", got.src_b, want.src_b);
    d.ref("dst", got.dst, want.dst);
    d.ref("dst2", got.dst2, want.dst2);
    d.check("reads_flags", got.reads_flags, want.reads_flags);
    d.check("writes_flags", got.writes_flags, want.writes_flags);
    d.check("privileged", got.privileged, want.privileged);
    d.check("pc", got.pc, want.pc);
    d.check("prediction.taken", got.pred_taken, want.pred_taken);
    d.check("prediction.target", got.pred_target, want.pred_target);
    d.check("fault.valid", got.fault.valid, want.fault.valid);
    if (want.fault.valid) {
        d.check("fault.vector", got.fault.vector, want.fault.vector);
        d.check("fault.status_type", got.fault.status_type, want.fault.status_type);
        // The access names the MMU's fault, so it means nothing without one.
        if (want.fault.status_type != FAULT_NONE)
            d.check("fault.access", got.fault.access, want.fault.access);
    }
    if (got.op_class != want.op_class) return;

    switch (want.op_class) {
        case OPC_ALU:
        case OPC_MEM:
            // The ALU computes both an ALU op's result and an access's address.
            d.check("alu_fn", got.alu_fn, want.alu_fn);
            d.check("b_is_imm", got.b_is_imm, want.b_is_imm);
            if (want.b_is_imm) d.check("imm", got.imm, want.imm);
            if (want.op_class == OPC_MEM) {
                d.check("store", got.store, want.store);
                d.check("size", got.size, want.size);
                // Sign extension is ignored for stores and word loads.
                if (!want.store && want.size != SZ_WORD)
                    d.check("sign_extend", got.sign_extend, want.sign_extend);
            }
            break;
        case OPC_BRANCH:
            d.check("indirect", got.indirect, want.indirect);
            if (!want.indirect) {
                d.check("cond", got.cond, want.cond);
                d.check("target", got.target, want.target);
            }
            break;
        case OPC_FUNIT:
            d.check("funit_op", got.funit_op, want.funit_op);
            break;
        case OPC_RDSYS:
        case OPC_WRSYS:
            d.check("sysdev", got.sysdev, want.sysdev);
            d.check("sysreg", got.sysreg, want.sysreg);
            break;
        case OPC_RDSPR:
        case OPC_WRSPR:
            d.check("spr", got.spr, want.spr);
            break;
        case OPC_IRQ_MASK:
            d.check("irq_enable", got.irq_enable, want.irq_enable);
            break;
        default:
            break;
    }
}

// ── The bench ──────────────────────────────────────────────────────────────

struct Bench {
    Vpenumbra4_decode_test* dut = new Vpenumbra4_decode_test;
    Rng  rnd;
    long classes[OP_CLASSES] = {};
    long illegal[4]          = {};   // by format
    long passed_faults       = 0;

    Op read_op() {
        Op o;
        o.op_class     = dut->o_op_class;
        o.alu_fn       = dut->o_alu_fn;
        o.src_a        = {(bool)dut->o_src_a_en, (bool)dut->o_src_a_user, dut->o_src_a_index};
        o.src_b        = {(bool)dut->o_src_b_en, (bool)dut->o_src_b_user, dut->o_src_b_index};
        o.dst          = {(bool)dut->o_dst_en, (bool)dut->o_dst_user, dut->o_dst_index};
        o.dst2         = {(bool)dut->o_dst2_en, (bool)dut->o_dst2_user, dut->o_dst2_index};
        o.b_is_imm     = dut->o_b_is_imm;
        o.imm          = dut->o_imm;
        o.reads_flags  = dut->o_reads_flags;
        o.writes_flags = dut->o_writes_flags;
        o.cond         = dut->o_cond;
        o.indirect     = dut->o_indirect;
        o.target       = dut->o_target;
        o.store        = dut->o_store;
        o.size         = dut->o_size;
        o.sign_extend  = dut->o_sign_extend;
        o.funit_op     = dut->o_funit_op;
        o.sysdev       = dut->o_sysdev;
        o.sysreg       = dut->o_sysreg;
        o.spr          = dut->o_spr;
        o.irq_enable   = dut->o_irq_enable;
        o.privileged   = dut->o_privileged;
        o.pc           = dut->o_pc;
        o.pred_taken   = dut->o_pred_taken;
        o.pred_target  = dut->o_pred_target;
        o.fault        = {(bool)dut->o_fault_valid, dut->o_fault_vector,
                          dut->o_fault_status_type, dut->o_fault_access};
        return o;
    }

    // Decodes one word, with a random prediction and, unless a fault is
    // given, an invalid fault whose other fields are junk.
    void run(uint32_t insn, uint32_t pc, bool faulted = false) {
        Fetch f;
        f.insn        = insn;
        f.pc          = pc;
        f.pred_taken  = rnd.next() & 1;
        f.pred_target = rnd.next() & ~3u;
        uint32_t r    = rnd.next();
        f.fault       = {faulted, (int)(r & 0xF), (int)((r >> 4) & 0xF), (int)((r >> 8) & 0x7)};

        dut->i_insn              = f.insn;
        dut->i_pc                = f.pc;
        dut->i_pred_taken        = f.pred_taken;
        dut->i_pred_target       = f.pred_target;
        dut->i_fault_valid       = f.fault.valid;
        dut->i_fault_vector      = f.fault.vector;
        dut->i_fault_status_type = f.fault.status_type;
        dut->i_fault_access      = f.fault.access;
        dut->eval();

        Op want = ref_decode(f);
        Op got  = read_op();
        Diff d;
        compare(d, got, want);

        tests++;
        if (d.count) {
            errors++;
            if (errors <= 10) {
                char word[160];
                describe(word, sizeof(word), insn);
                printf("  FAIL: insn 0x%08x pc 0x%08x%s: %s\n        %s\n", insn, pc,
                       faulted ? " (fetch faulted)" : "", word, d.text);
            }
        }

        classes[want.op_class]++;
        if (faulted) {
            passed_faults++;
        } else if (want.op_class == OPC_TRAP && want.fault.vector == VEC_ILLEGAL) {
            illegal[bits(insn, 31, 30)]++;
        }
    }

    uint32_t random_pc() { return rnd.next() & ~3u; }

    // Every op, register pair, F bit and [15:8] field, with junk in [7:0].
    void sweep_r() {
        for (uint32_t op = 0; op < 32; op++)
        for (uint32_t rd = 0; rd < 16; rd++)
        for (uint32_t rs = 0; rs < 16; rs++)
        for (uint32_t fl = 0; fl < 2; fl++)
        for (uint32_t hi = 0; hi < 16; hi++)
        for (uint32_t lo = 0; lo < 16; lo++) {
            uint32_t insn = (0u << 30) | (op << 25) | (rd << 21) | (rs << 17)
                          | (fl << 16) | (hi << 12) | (lo << 8) | (rnd.next() & 0xFFu);
            run(insn, random_pc());
        }
    }

    // A 16-bit immediate: an edge every sign and shift rule turns on, or
    // a random value.
    uint32_t imm16(int pattern) {
        static const uint32_t EDGES[] = {0x0000, 0x0001, 0x001F, 0x0020,
                                         0x7FFF, 0x8000, 0x8001, 0xFFFF};
        const int n = sizeof(EDGES) / sizeof(EDGES[0]);
        return pattern < n ? EDGES[pattern] : (rnd.next() & 0xFFFFu);
    }
    static const int IMM_PATTERNS = 16;

    // Every op and register with every spare pattern, junk in the spare.
    void sweep_l() {
        for (uint32_t op = 0; op < 16; op++)
        for (uint32_t rd = 0; rd < 16; rd++)
        for (uint32_t spare = 0; spare < 64; spare++)
        for (int p = 0; p < IMM_PATTERNS; p++) {
            uint32_t insn = (1u << 30) | (op << 26) | (rd << 22) | (spare << 16) | imm16(p);
            run(insn, random_pc());
        }
    }

    // Every L, size, SE, data and base register, with every spare pattern.
    void sweep_m() {
        for (uint32_t ld = 0; ld < 2; ld++)
        for (uint32_t sz = 0; sz < 4; sz++)
        for (uint32_t se = 0; se < 2; se++)
        for (uint32_t rd = 0; rd < 16; rd++)
        for (uint32_t rb = 0; rb < 16; rb++)
        for (int p = 0; p < IMM_PATTERNS; p++)
        for (uint32_t spare = 0; spare < 4; spare++) {
            uint32_t insn = (2u << 30) | (ld << 29) | (sz << 27) | (se << 26)
                          | (rd << 22) | (rb << 18) | (imm16(p) << 2) | spare;
            run(insn, random_pc());
        }
    }

    // Every condition against offsets at both ends of their range, from
    // PCs where the target wraps, with every spare pattern.
    void sweep_b() {
        static const uint32_t OFFSETS[] = {0x000000, 0x000001, 0x1FFFFF, 0x200000, 0x3FFFFF};
        static const uint32_t PCS[]     = {0x00000000, 0xFFFFFFFC, 0x7FFFFFFC, 0x80000000};
        const int n_off = sizeof(OFFSETS) / sizeof(OFFSETS[0]);
        const int n_pc  = sizeof(PCS) / sizeof(PCS[0]);
        for (uint32_t cond = 0; cond < 16; cond++)
        for (int o = 0; o < 16; o++)
        for (int p = 0; p < 8; p++)
        for (uint32_t spare = 0; spare < 16; spare++) {
            uint32_t off22 = o < n_off ? OFFSETS[o] : (rnd.next() & 0x3FFFFFu);
            uint32_t pc    = p < n_pc ? PCS[p] : random_pc();
            run((3u << 30) | (cond << 26) | (off22 << 4) | spare, pc);
        }
    }

    // Random words behind random fetch faults.
    void sweep_faults() {
        for (int i = 0; i < 200000; i++) run(rnd.next(), random_pc(), true);
    }

    void report_coverage() {
        printf("  ops by class:");
        for (int c = 0; c < OP_CLASSES; c++) printf(" %s %ld", CLASS_NAMES[c], classes[c]);
        printf("\n  illegal by format: R %ld, L %ld, M %ld, B %ld; fetch faults %ld\n",
               illegal[0], illegal[1], illegal[2], illegal[3], passed_faults);

        for (int c = 0; c < OP_CLASSES; c++) {
            tests++;
            if (classes[c] == 0) {
                errors++;
                printf("  FAIL [coverage]: no op of class %s\n", CLASS_NAMES[c]);
            }
        }
        // Formats R, L and M each have illegal forms; every B form is legal.
        static const char* const FORMATS = "RLM";
        for (int fmt = 0; fmt < 3; fmt++) {
            tests++;
            if (illegal[fmt] == 0) {
                errors++;
                printf("  FAIL [coverage]: no illegal Format %c form\n", FORMATS[fmt]);
            }
        }
    }
};

int main(int argc, char** argv) {
    Verilated::commandArgs(argc, argv);
    Bench b;
    b.sweep_r();
    b.sweep_l();
    b.sweep_m();
    b.sweep_b();
    b.sweep_faults();
    b.report_coverage();

    printf("penumbra4_decode: %ld/%ld checks passed\n", tests - errors, tests);
    if (errors) printf("  *** %ld FAILED ***\n", errors);

    b.dut->final();
    delete b.dut;
    return errors ? 1 : 0;
}
