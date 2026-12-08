; AD7606 Rev. G Table 3 and Figure 6, VDRIVE >= 2.7 V.
; CS falling presents the MSB. SCLK rising changes DOUT after t22 (7 ns
; min) and by t19 (32 ns max). Sample after falling, before the next rise.
; The 200/250 MHz routines use 7/9 and 9/11 clocks low/high, respectively.
; Both deliver 80 ns periods, low >= 35 ns, high >= 44 ns, CS setup >= 35 ns.
; R14 = destination; R30.11/12 = SCLK/CS_N; R31.6/7 = DOUTA/DOUTB.

DUAL_SETUP .macro
        CLR     R30, R30, 12
        LDI     R16, 0
        LDI     R17, 0
        MOV     R0, R0
        MOV     R0, R0
        MOV     R0, R0
        MOV     R0, R0
        .endm

DUAL_LOW .macro
        CLR     R30, R30, 11
        MOV     R0, R31
        LSL     R16, R16, 1
        LSL     R17, R17, 1
        LSR     R1, R0, 6
        AND     R1, R1, 1
        OR      R16, R16, R1
        .endm

DUAL_HIGH .macro
        SET     R30, R30, 11
        LSR     R1, R0, 7
        AND     R1, R1, 1
        OR      R17, R17, R1
        MOV     R0, R0
        MOV     R0, R0
        MOV     R0, R0
        MOV     R0, R0
        MOV     R0, R0
        .endm

DUAL_FINISH .macro
        MOV     R0, R0
        SET     R30, R30, 12
        SBBO    &R16.w2, R14, 0, 2
        SBBO    &R16.w0, R14, 2, 2
        SBBO    &R17.w2, R14, 4, 2
        SBBO    &R17.w0, R14, 6, 2
        JMP     R3.w2
        .endm

        .sect   ".text:read_dual_dout_32_asm"
        .global read_dual_dout_32_asm
read_dual_dout_32_asm:
        DUAL_SETUP
        LOOP    L_200_done, 32
        DUAL_LOW
        DUAL_HIGH
L_200_done:
        DUAL_FINISH

        .sect   ".text:read_dual_dout_32_250_asm"
        .global read_dual_dout_32_250_asm
read_dual_dout_32_250_asm:
        DUAL_SETUP
        MOV     R0, R0
        MOV     R0, R0
        LOOP    L_250_done, 32
        DUAL_LOW
        MOV     R0, R0
        MOV     R0, R0
        DUAL_HIGH
        MOV     R0, R0
        MOV     R0, R0
L_250_done:
        DUAL_FINISH
