; Mini65 CIO XEX loader stub
;
; Loaded at $0400 by the emulator when -o cioload is used.
; Opens CIO channel 1 on "C:", reads XEX headers and segments using
; CIO GETCHR, executes INIT vectors and finally closes the channel and
; jumps to RUNAD (preloaded with the first segment start as fallback).

CIOV    = $E456
IOCB    = $0340
ICCOM   = IOCB + 2
ICBAL   = IOCB + 4
ICBAH   = IOCB + 5
ICBLL   = IOCB + 8
ICBLH   = IOCB + 9
ICAX1   = IOCB + 10
RUNAD   = $02E0
INITAD  = $02E2

        opt f+h-
        org $400

start:
        ; OPEN CIO channel 1 on "C:"
        LDA #<cname
        STA ICBAL+$10
        LDA #>cname
        STA ICBAH+$10
        .if >cname <> 4
        LDA #4
        .endif
        STA ICAX1+$10   ; read mode = 4
        LDY #3
        JSR cio_l0
        BMI fault

read_segment:
        ; Default INITAD to the rw_eof RTS so call_init is a no-op unless
        ; the loaded segment sets an INIT vector.
        LDA #<rw_eof
        STA INITAD
        LDA #>rw_eof
        STA INITAD+1

read_header:
        JSR read_word
        BMI finish
        TAY

        ; Skip any number of $FFFF sync words
        AND WORD
        CMP #$FF
        BEQ read_header

got_start:
        ; Store first segment start in RUNAD as fallback RUN address
        LDA WORD
        TAX
        LDA RUNAD
        ORA RUNAD+1
        BNE have_first
        STX RUNAD
        STY RUNAD+1
have_first:
        STX ICBAL+$10
        STY ICBAH+$10
        ; Read segment end address
        JSR read_word
        BMI finish
        TAY
        ; Compute inclusive length (end - start + 1)
        INC WORD
        BNE skip_l
        INY
skip_l: LDA WORD
        SEC
        SBC ICBAL+$10
        STA ICBLL+$10
        TYA
        SBC ICBAH+$10
        STA ICBLH+$10

        JSR CIOV
        BMI finish

segment_done:
        ; Call INIT vector if one was loaded (otherwise the rw_eof RTS)
        JSR call_init
        JMP read_segment

fault:
        BRK

; Indirect jump through INITAD; returns via the target routine's RTS
; (or the rw_eof RTS when no INIT vector was loaded)
call_init:
        JMP (INITAD)

finish:
        ; Close CIO channel 1
        LDY #12
        JSR cio_cm
        ; Jump to RUN address (RUNAD holds the first start if no RUN vector
        ; was loaded)
        JMP (RUNAD)

; Reads a two-byte little-endian word: stores the low byte in WORD and
; returns the high byte in A with N clear.  On EOF/error returns to caller
; with N set.
read_word:
        JSR get_byte
        BMI rw_eof
        STA WORD

; Reads one byte through a zero-length CIO GETCHR into A.
; On EOF/error returns to caller with N set.
get_byte:
        LDY #7
cio_l0: LDA #0
        STA ICBLL+$10
        STA ICBLH+$10
cio_cm: STY ICCOM+$10
        LDX #$10
        JMP CIOV
rw_eof: RTS             ; RTS no-op used as INITAD sentinel and EOF return

cname:
        .byte 'C', $9B      ; C: device identifier (ATASCII EOL terminated)

; Workspace after the stub
WORD:    .ds 1          ; read_word low byte storage

