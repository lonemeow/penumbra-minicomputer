; test_deferred_bus_fault.s — A cacheable store's bus fault, taken deferred
; REQUIRES: mmu wrspr deferred-bus-fault
;
; A cacheable store may complete before the bus answers its write; when
; the bus faults the write, the fault is taken at a later instruction as a
; deferred bus fault (doc/system/architecture.md, "Deferred Bus Faults").
; The store runs in user mode, so the status's mode bit is put to the
; test: a deferred bus fault reports none.
;
; Tests:
;   1. Map the ROM page user-accessible, and VPN 5 (0x5000), cacheable
;      and user-accessible, onto PPN 0xF0000 (phys 0xF0000000), where no
;      device answers
;   2. ERET to user mode, store to 0x5000, and wait for the fault
;   3. The handler sees FAULT_STATUS = TYPE 0101 with W alone, USR clear;
;      FAULT_ADDR = 0xF0000000, the physical address; EPC not the store's
;   4. ERET resumes where the trap was taken, and the fault is not taken
;      again
;   5. The user code BREAKs with R1 = 1
;
; Result: R1=1 PASS, R1=0 FAIL

.equ USER_RWXC,  0xFD          ; V|C|R|W|X|U|G — user-accessible, cacheable
.equ PROBE_VA,   0x5000        ; VPN 5
.equ PROBE_PA,   0xF0000000    ; where no device answers
.equ DEFERRED_W, 0x205         ; TYPE = FAULT_DEFERRED_BUS, W, no USR

_start:
    BL   tlb_init                  ; the TLB is undefined after reset
    LLI  R1, #0                    ; assume fail
    LLI  R11, #0                   ; deferred bus faults taken

    ; ── Install the bus fault handler at vector 0 ───────────
    LA   R2, #bus_fault_handler
    STW  R2, [R0 + #0]

    ; ── Map the ROM page, user-accessible: the user code runs from it ──
    LI   R2, #0x0FFFF000
    BL   tlb_slot
    WRSYS R2, #MMU, #TLB_INDEX
    LI   R3, #0x0FFFF000
    WRSYS R3, #MMU, #TLB_VPN
    LI   R3, #0xFFFF00F9           ; PPN=0xFFFF0, V|R|W|X|U|G
    WRSYS R3, #MMU, #TLB_PTE

    ; ── Map VPN 5 → PPN 0xF0000, cacheable, with no device behind it ──
    LI   R2, #0x500
    BL   tlb_slot
    WRSYS R2, #MMU, #TLB_INDEX
    LLI  R3, #0x0500               ; {VPN=0x00005, ASID=0x00}
    WRSYS R3, #MMU, #TLB_VPN
    LI   R3, #0xF00000FD           ; {PPN=0xF0000, SW=0x00, flags=USER_RWXC}
    WRSYS R3, #MMU, #TLB_PTE

    ; ── Enable the MMU and drop to user mode at user_code ───
    LLI  R4, #1
    WRSYS R4, #MMU, #MMUCR
    WRSPR ESR, R0                  ; SR = 0: user mode, interrupts off
    LA   R3, #user_code
    WRSPR EPC, R3
    ERET

; ═══════════════════════════════════════════════════════════════
; User-mode code: R5-R7 and R10; R11 counts the faults taken
; ═══════════════════════════════════════════════════════════════
user_code:
    LLI  R5, #PROBE_VA
    LLI  R6, #0x5A
    LI   R10, #0x1000              ; iterations to wait for the fault
store:
    STW  R6, [R5]                  ; completes; the bus faults its write
    LLI  R7, #0
wait:
    CMP  R11, #0
    BNE  taken
    ADD  R7, #1
    CMP  R7, R10
    BNE  wait
    B    user_fail                 ; the fault never came
taken:
    LLI  R7, #0
settle:
    ADD  R7, #1
    CMP  R7, #64
    BNE  settle
    CMP  R11, #1                   ; taken once
    BNE  user_fail
    LLI  R1, #1
user_fail:
    BREAK

; ═══════════════════════════════════════════════════════════════
; Bus fault handler (supervisor mode): R8, R9 scratch
; ═══════════════════════════════════════════════════════════════
bus_fault_handler:
    ; TYPE 0101 and W, USR clear though the store ran in user mode
    RDSYS R8, #MMU, #FAULT_STATUS
    LLI   R9, #DEFERRED_W
    CMP   R8, R9
    BNE   handler_fail

    ; The write's physical address, not its virtual one
    RDSYS R8, #MMU, #FAULT_ADDR
    LI    R9, #PROBE_PA
    CMP   R8, R9
    BNE   handler_fail

    ; Taken at a later instruction than the store
    RDSPR R8, EPC
    LA    R9, #store
    CMP   R8, R9
    BEQ   handler_fail

    ADD   R11, #1
    ERET                           ; resume where the trap was taken

handler_fail:
    LLI   R1, #0
    BREAK

.include "mmu.inc"
