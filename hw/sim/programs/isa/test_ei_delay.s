; test_ei_delay.s — EI's one-instruction delay
; REQUIRES: timer irq
;
; With the timer's interrupt already requested and SR.I clear, an EI and
; then an ADD: the ADD runs before the interrupt is taken
; (doc/system/architecture.md, "EI — Enable Interrupts"), and the
; interrupt is taken after it.
;   1. The timer underflows once with its interrupt output on, and the
;      test waits for UDF, so the request stands before the EI.
;   2. EI, then ADD R9, R8 with R9 = 0 and R8 = 1.
;   3. The handler finds R9 = 1: the interrupt did not replace the ADD.
; The wait after the ADD is bounded, so an interrupt that never comes
; fails rather than hangs.
;
; Result: R1=1 PASS, R1=0 FAIL

.equ TIMEOUT, 10000           ; polls before a wait gives up
.equ CR_ONE_SHOT_IRQ, 0x03    ; TICK_EN | IRQ_EN

_start:
    LLI  R1, #0               ; assume fail
    LLI  R8, #1               ; decrement constant
    DI

    LA   R2, #timer_handler
    STW  R2, [R0 + #4]        ; vector 1, VEC_TIMER

    ; ── 1: request the interrupt while it is masked ──────────
    LLI  R3, #0
    WRSYS R3, #TIMER, #TM_CR
    WRSYS R3, #TIMER, #TM_COUNT
    LLI  R3, #1
    WRSYS R3, #TIMER, #TM_STATUS    ; clear UDF
    LLI  R3, #CR_ONE_SHOT_IRQ
    WRSYS R3, #TIMER, #TM_CR

    LLI  R5, #TIMEOUT
wait_request:
    RDSYS R2, #TIMER, #TM_STATUS
    CMPI R2, #1
    BEQ  requested
    SUB  R5, R8
    BNE  wait_request
    B    fail
requested:

    ; ── 2: EI, then the op its delay covers ──────────────────
    LLI  R9, #0
    EI
    ADD  R9, R8

    LLI  R5, #TIMEOUT
wait_interrupt:
    SUB  R5, R8
    BNE  wait_interrupt
    B    fail

; ── 3: the handler ───────────────────────────────────────────
timer_handler:
    LLI  R3, #0
    WRSYS R3, #TIMER, #TM_CR        ; stop
    LLI  R3, #1
    WRSYS R3, #TIMER, #TM_STATUS    ; withdraw the request
    CMPI R9, #1
    BNE  fail
    LLI  R1, #1               ; PASS
fail:
    BREAK
