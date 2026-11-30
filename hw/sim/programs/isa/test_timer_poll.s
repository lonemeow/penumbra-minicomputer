; test_timer_poll.s — the interval timer (sysreg device 7), polled
; REQUIRES: timer
;
; Checks the device's contract (doc/system/sysregs.md, "Device 7:
; TIMER") with its interrupt output off, so it needs no interrupt
; delivery:
;   1. TMFREQ reads non-zero;
;   2. TMRELOAD and TMCOUNT keep 16 bits of a write;
;   3. a stopped timer holds its count;
;   4. one-shot: UDF sets once the count runs out, and TICK_EN clears;
;   5. UDF is write-1-to-clear: writing 0 leaves it, writing 1 clears it;
;   6. periodic: UDF sets again once cleared, and TICK_EN stays set;
;   7. a reserved register reads 0.
;
; Each wait for UDF is bounded, so a timer that never underflows fails
; rather than hangs.
;
; Result: R1=1 PASS, R1=0 FAIL

.equ TIMEOUT, 10000           ; polls before a wait for UDF gives up
.equ HOLD_SPINS, 256          ; iterations a stopped count must survive
.equ CR_PERIODIC, 0x05        ; TICK_EN | AUTOLOAD

_start:
    LLI  R1, #0               ; assume fail
    LLI  R8, #1               ; decrement constant

    ; ── 1: TMFREQ reads non-zero ─────────────────────────────
    RDSYS R2, #TIMER, #TM_FREQ
    CMPI R2, #0
    BEQ  fail

    ; ── 2: TMRELOAD and TMCOUNT keep 16 bits ─────────────────
    LLI  R3, #0
    WRSYS R3, #TIMER, #TM_CR  ; stopped
    LI   R3, #0xABCD1234
    WRSYS R3, #TIMER, #TM_RELOAD
    RDSYS R2, #TIMER, #TM_RELOAD
    LI   R4, #0x1234
    CMP  R2, R4
    BNE  fail
    LI   R3, #0x5678002A
    WRSYS R3, #TIMER, #TM_COUNT
    RDSYS R2, #TIMER, #TM_COUNT
    CMPI R2, #0x2A
    BNE  fail

    ; ── 3: a stopped timer holds its count ───────────────────
    LLI  R5, #HOLD_SPINS
hold:
    SUB  R5, R8
    BNE  hold
    RDSYS R2, #TIMER, #TM_COUNT
    CMPI R2, #0x2A
    BNE  fail

    ; ── 4: one-shot ──────────────────────────────────────────
    LLI  R3, #1
    WRSYS R3, #TIMER, #TM_STATUS    ; clear UDF
    RDSYS R2, #TIMER, #TM_STATUS
    CMPI R2, #0
    BNE  fail
    LLI  R3, #3
    WRSYS R3, #TIMER, #TM_COUNT
    LLI  R3, #TM_TICK_EN
    WRSYS R3, #TIMER, #TM_CR

    LLI  R5, #TIMEOUT
wait_one_shot:
    RDSYS R2, #TIMER, #TM_STATUS
    CMPI R2, #1
    BEQ  one_shot_done
    SUB  R5, R8
    BNE  wait_one_shot
    B    fail
one_shot_done:
    RDSYS R2, #TIMER, #TM_CR
    CMPI R2, #0               ; the underflow cleared TICK_EN
    BNE  fail

    ; ── 5: UDF is write-1-to-clear ───────────────────────────
    LLI  R3, #0
    WRSYS R3, #TIMER, #TM_STATUS
    RDSYS R2, #TIMER, #TM_STATUS
    CMPI R2, #1
    BNE  fail
    LLI  R3, #1
    WRSYS R3, #TIMER, #TM_STATUS
    RDSYS R2, #TIMER, #TM_STATUS
    CMPI R2, #0
    BNE  fail

    ; ── 6: periodic ──────────────────────────────────────────
    LLI  R3, #2
    WRSYS R3, #TIMER, #TM_RELOAD
    WRSYS R3, #TIMER, #TM_COUNT
    LLI  R3, #CR_PERIODIC
    WRSYS R3, #TIMER, #TM_CR

    LLI  R5, #TIMEOUT
wait_first_period:
    RDSYS R2, #TIMER, #TM_STATUS
    CMPI R2, #1
    BEQ  first_period_done
    SUB  R5, R8
    BNE  wait_first_period
    B    fail
first_period_done:
    LLI  R3, #1
    WRSYS R3, #TIMER, #TM_STATUS

    LLI  R5, #TIMEOUT
wait_second_period:
    RDSYS R2, #TIMER, #TM_STATUS
    CMPI R2, #1
    BEQ  second_period_done
    SUB  R5, R8
    BNE  wait_second_period
    B    fail
second_period_done:
    RDSYS R2, #TIMER, #TM_CR
    CMPI R2, #CR_PERIODIC     ; still counting
    BNE  fail
    LLI  R3, #0
    WRSYS R3, #TIMER, #TM_CR  ; stop
    LLI  R3, #1
    WRSYS R3, #TIMER, #TM_STATUS

    ; ── 7: a reserved register reads 0 ───────────────────────
    RDSYS R2, #TIMER, #15
    CMPI R2, #0
    BNE  fail

    LLI  R1, #1               ; PASS
fail:
    BREAK
