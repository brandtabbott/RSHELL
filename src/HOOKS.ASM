; HOOKS.ASM - interrupt trampolines for RSHELL (Open Watcom WASM, 8086)
;
; INT 29h (DOS fast console output) and INT 28h (DOS idle, called while
; DOS waits for keyboard input) are hooked while a child command runs.
;
; Both arrive with DOS on a tiny internal stack, so the trampolines switch
; to a private stack in DGROUP (SS == DS == DGROUP, as the C code expects)
; before calling into C. A busy flag guards against re-entry.
;
;   INT 29h: AL = character. Not chained; the C side draws it in the pane.
;   INT 28h: chained to the previous handler afterwards.
;   INT 16h: serviced before chaining; a blocking read waits here,
;            servicing the network, until a key is in the buffer.
;
;   INT 08h: (timer tick) chained first; then serviced with interrupts on,
;            for programs that give the other hooks no turns.
;
; KbdSim delivers a key the way the keyboard does: it runs the INT 9 chain
; single-stepped and answers reads of the keyboard port itself (see below).

.8086

DGROUP  GROUP   _DATA, _BSS

_DATA   SEGMENT WORD PUBLIC 'DATA'
        ; Defined in RSHELL.CPP; used by the INT 29h fast path.
        EXTRN   OutBuf:BYTE
        EXTRN   OutLen:WORD
        EXTRN   CurCol:BYTE
        EXTRN   PaneW:BYTE
        EXTRN   CurAttr:BYTE
        EXTRN   PaneDirty:BYTE
        EXTRN   DebugMarks:BYTE
        EXTRN   ShLast:DWORD
        EXTRN   VidLast:DWORD
_DATA   ENDS

_BSS    SEGMENT WORD PUBLIC 'BSS'
hk_stack    db  3072 dup(?)
hk_top      label word
saved_ss    dw  ?
saved_sp    dw  ?
in_hook     db  ?
_BSS    ENDS


_TEXT   SEGMENT BYTE PUBLIC 'CODE'
        ASSUME  CS:_TEXT, DS:DGROUP

        EXTRN   hookOut:NEAR
        EXTRN   hookIdle:NEAR
        EXTRN   hookKbd:NEAR
        EXTRN   hookTick:NEAR

        PUBLIC  Old28
        PUBLIC  Int29Tramp
        PUBLIC  Int28Tramp
        PUBLIC  Old16
        PUBLIC  Int16Tramp
        PUBLIC  Old29
        PUBLIC  Pass29

Old28   dd      0
Old16   dd      0
Old29   dd      0
Pass29  db      0               ; 1: hand INT 29h straight to Old29


SAVE_REGS MACRO
        push    ax
        push    bx
        push    cx
        push    dx
        push    si
        push    di
        push    bp
        push    ds
        push    es
ENDM

RESTORE_REGS MACRO
        pop     es
        pop     ds
        pop     bp
        pop     di
        pop     si
        pop     dx
        pop     cx
        pop     bx
        pop     ax
ENDM

; Switch to the private stack. Jumps to busyLabel if already inside a hook.
ENTER_HOOK MACRO busyLabel
        mov     bx, DGROUP
        mov     ds, bx
        cmp     in_hook, 0
        jne     busyLabel
        mov     in_hook, 1
        mov     saved_ss, ss
        mov     saved_sp, sp
        cli
        mov     ss, bx
        mov     sp, offset DGROUP:hk_top
        sti
        mov     es, bx
        cld
ENDM

; The C code treats DS as scratch (it reaches DGROUP through SS), so DS is
; not DGROUP anymore when it returns. Reload it before touching our vars.
LEAVE_HOOK MACRO
        mov     bx, DGROUP
        mov     ds, bx
        cli
        mov     ss, saved_ss
        mov     sp, saved_sp
        sti
        mov     in_hook, 0
ENDM


Int29Tramp PROC FAR
        cmp     cs:Pass29, 0            ; screen mode switched on mid-command:
        je      i29_hook                ; let DOS output reach the real screen
        jmp     dword ptr cs:Old29
i29_hook:
        ; Fast path, with interrupts still off so that no other hook can
        ; cut in: a printable character that fits on the line, in a batch
        ; that is already open and has room, goes straight into the pane
        ; (shadow and, unless a redraw is pending, the screen) and the
        ; batch. Everything else - control characters, the first and last
        ; character of a batch, -debug - takes the long way through hookOut.
        cmp     al, 20h
        jb      i29_slow
        push    ds
        push    bx
        mov     bx, DGROUP
        mov     ds, bx
        mov     bx, OutLen
        dec     bx
        cmp     bx, 509                 ; OutLen 1..510
        ja      i29_slow2
        mov     bl, in_hook
        or      bl, DebugMarks
        jnz     i29_slow2
        mov     bl, CurCol
        cmp     bl, PaneW
        jae     i29_slow2
        push    es
        push    di
        push    ax
        xor     bh, bh
        mov     di, OutLen
        mov     OutBuf[di], al
        inc     di
        mov     OutLen, di
        mov     ah, CurAttr
        shl     bx, 1
        les     di, ShLast
        mov     es:[di+bx], ax
        cmp     PaneDirty, 0
        jne     i29_fast_done
        les     di, VidLast
        mov     es:[di+bx], ax
i29_fast_done:
        inc     CurCol
        pop     ax
        pop     di
        pop     es
        pop     bx
        pop     ds
        iret
i29_slow2:
        pop     bx
        pop     ds
i29_slow:
        SAVE_REGS
        ENTER_HOOK i29_busy
        xor     ah, ah                  ; AL = char -> AX
        call    hookOut
        LEAVE_HOOK
i29_busy:
        RESTORE_REGS
        iret
Int29Tramp ENDP


Int28Tramp PROC FAR
        SAVE_REGS
        ENTER_HOOK i28_busy
        call    hookIdle
        LEAVE_HOOK
i28_busy:
        RESTORE_REGS
        jmp     dword ptr cs:Old28
Int28Tramp ENDP

; INT 16h (BIOS keyboard). Full-screen programs wait for keys here rather
; than through DOS, so this is where screen mode gets its turns.
;   AH=01h/11h (key ready?) and 02h/12h (shift state; EDIT polls this
;   while a menu is open): service, then let the BIOS answer.
;   AH=00h/10h (read key):   service in a loop until the BIOS says a key is
;                            ready, then let the BIOS return it.
;   anything else:           straight to the BIOS.
Int16Tramp PROC FAR
        cmp     byte ptr cs:SimActive, 0
        jne     i16_sim
        sti
        cmp     ah, 00h
        je      i16_read
        cmp     ah, 10h
        je      i16_read
        cmp     ah, 01h
        je      i16_peek
        cmp     ah, 11h
        je      i16_peek
        cmp     ah, 02h
        je      i16_peek
        cmp     ah, 12h
        je      i16_peek
        jmp     dword ptr cs:Old16
i16_peek:
        call    service16
        jmp     dword ptr cs:Old16
i16_read:
        push    ax
i16_wait:
        call    service16
        pop     ax
        push    ax
        inc     ah                      ; 00h -> 01h, 10h -> 11h
        pushf
        call    dword ptr cs:Old16      ; ZF=1: no key yet
        jz      i16_wait
        pop     ax
        jmp     dword ptr cs:Old16

        ; Called from inside a simulated keyboard interrupt: EDIT's INT 9
        ; handler fetches the key from the BIOS right away, several calls
        ; per key. The BIOS keyboard services need no watching, so they run
        ; at full speed; the stepping resumes on the way out.
i16_sim:
        push    ax
        pushf
        pop     ax
        and     ah, 0FEh
        push    ax
        popf
        pop     ax
        pushf
        call    dword ptr cs:Old16
        push    ax
        pushf
        pop     ax
        or      ah, 01h
        push    ax
        popf                            ; the trap flag takes effect one
        pop     ax                      ;  instruction late, so the caller's
        retf    2                       ;  next instruction is seen again
Int16Tramp ENDP

service16 PROC NEAR
        SAVE_REGS
        ENTER_HOOK s16_busy
        call    hookKbd
        LEAVE_HOOK
s16_busy:
        RESTORE_REGS
        ret
service16 ENDP


; INT 08h (timer tick). The BIOS and everybody else go first, which also
; ends the interrupt at the PIC. Then, with interrupts on again, the tick
; does what the other hooks do, for a program that never asks DOS or the
; BIOS for a key: EDIT with a menu open just waits for its own INT 9 handler
; to tell it something happened.
        PUBLIC  Int08Tramp
        PUBLIC  OldTick

OldTick dd      0

Int08Tramp PROC FAR
        pushf
        call    dword ptr cs:OldTick
        SAVE_REGS
        ENTER_HOOK i08_busy
        call    hookTick
        LEAVE_HOOK
i08_busy:
        RESTORE_REGS
        iret
Int08Tramp ENDP


; Screen comparison helpers (screen mode). Word-at-a-time string compares.
;   DX:AX = a, CX:BX = b, SI = word count (> 0).
; ScrFirstDiff returns the index of the first differing word, or the count
; if all are equal. ScrLastDiff returns the index of the last differing
; word (call it only when one exists).

        PUBLIC  ScrFirstDiff
        PUBLIC  ScrLastDiff

ScrFirstDiff PROC NEAR
        push    ds
        push    es
        push    di
        push    cx
        push    si
        mov     ds, dx
        mov     es, cx
        mov     di, bx
        mov     cx, si
        mov     si, ax
        cld
        repe    cmpsw
        pop     ax                      ; count
        je      fd_done                 ; every word matched
        sub     ax, cx
        dec     ax
fd_done:
        pop     cx
        pop     di
        pop     es
        pop     ds
        ret
ScrFirstDiff ENDP

ScrLastDiff PROC NEAR
        push    ds
        push    es
        push    di
        push    cx
        mov     ds, dx
        mov     es, cx
        mov     cx, si
        shl     si, 1
        sub     si, 2                   ; byte offset of the last word
        mov     di, bx
        add     di, si
        add     si, ax
        std
        repe    cmpsw
        cld
        mov     ax, cx                  ; words left = index of the mismatch
        pop     cx
        pop     di
        pop     es
        pop     ds
        ret
ScrLastDiff ENDP


; Keyboard simulation. A program with its own INT 9 handler (EDIT, QBasic,
; many full-screen programs) reads the scancode from port 60h itself and
; follows key presses and releases from there; keys that merely appear in
; the BIOS buffer leave it with half the story (EDIT opened a menu on Alt+F
; and then waited forever for Alt to be released).
;
; KbdSim( scancode ) makes the whole INT 9 chain - the program's handler,
; TSRs and the BIOS - see that scancode arrive, as far as software can tell.
; The 8086 cannot trap port I/O, so the chain runs single-stepped (trap
; flag) and Int01Sim looks at each instruction before it executes:
;
;   IN AL,60h          gets the scancode instead of the real port
;   IN AL,64h          (AT keyboard controller status) says "data ready"
;                      for the first few reads
;   OUT 20h,EOI        is skipped: no keyboard interrupt is in service
;   OUT 61h,bit 7      is skipped: the XT keyboard acknowledge, which would
;                      throw away a real key that happens to be waiting
;   INT n              is done by hand, because the real one switches the
;                      stepping off until the handler returns (and QBasic
;                      calls the previous keyboard handler with INT EFh)
;
; Everything else, including the BIOS turning the scancode into a key and
; into shift flags, runs as usual. Hardware interrupts are masked at the
; PIC meanwhile: on the 8086 an interrupt taken while single-stepping lets
; the next instruction through unseen.
;
; 8086/8088 detail: after a MOV or POP to a segment register the CPU runs
; one more instruction before it traps. Int01Sim looks ahead for that case;
; if the hidden instruction is one of the IN reads above, its result is
; replaced at the next trap (reads have no side effect worth undoing).
; Newer CPUs trap in between, which the same code handles.

        PUBLIC  KbdSim
        PUBLIC  SimSteps

SimScan     db  0               ; what port 60h reads as
SimStat     db  0               ; status reads still answered "data ready"
SimPend     db  0               ; look-ahead IN: 1 data, 2 status
SimMask     db  0               ; interrupt mask to put back
SimActive   db  0               ; inside KbdSim
SimPendLen  dw  0               ; length of that IN instruction
SimPendIP   dw  0               ; and where it is
SimPendCS   dw  0
SimSteps    dw  0               ; instructions stepped (for *kbd)
SimOld1     dd  0

; void KbdSim( unsigned scancode )      AX = scancode
KbdSim PROC NEAR
        push    bx
        push    cx
        push    dx
        push    si
        push    di
        push    bp
        push    ds
        push    es
        pushf
        cli
        mov     cs:SimScan, al
        mov     cs:SimActive, 1
        mov     cs:SimStat, 8
        mov     cs:SimSteps, 0
        in      al, 21h
        mov     cs:SimMask, al
        mov     al, 0FFh
        out     21h, al
        xor     bx, bx
        mov     es, bx
        mov     ax, es:[1*4]
        mov     word ptr cs:SimOld1, ax
        mov     ax, es:[1*4+2]
        mov     word ptr cs:SimOld1+2, ax
        mov     word ptr es:[1*4], offset Int01Sim
        mov     es:[1*4+2], cs

        ; What a keyboard interrupt would leave on the stack: the chain's
        ; final IRET comes back to ks_back with stepping and interrupts off.
        pushf
        push    cs
        mov     ax, offset ks_back
        push    ax
        ; Enter the chain through the trap handler, so that it sees the very
        ; first instruction too: a trap frame "returning" to the INT 9
        ; handler with the trap flag set.
        pushf
        pop     ax
        or      ah, 01h
        push    ax
        push    word ptr es:[9*4+2]
        push    word ptr es:[9*4]
        jmp     t_enter

ks_back:
        ; A handler that left with RETF 2 would leave the trap flag on.
        pushf
        pop     ax
        and     ah, 0FEh
        push    ax
        popf
        cli
        xor     bx, bx
        mov     es, bx
        mov     ax, word ptr cs:SimOld1
        mov     es:[1*4], ax
        mov     ax, word ptr cs:SimOld1+2
        mov     es:[1*4+2], ax
        mov     al, cs:SimMask
        out     21h, al
        mov     cs:SimActive, 0
        popf
        pop     es
        pop     ds
        pop     bp
        pop     di
        pop     si
        pop     dx
        pop     cx
        pop     bx
        ret
KbdSim ENDP


; Single-step handler while KbdSim runs. On entry the stack holds the
; address and flags of the instruction about to execute. AX and DX are the
; program's own (AL is where an IN delivers its result); only BX, SI and DS
; are used here.
Int01Sim PROC FAR
t_enter:
        push    bp
        mov     bp, sp                  ; [bp+2] IP, [bp+4] CS, [bp+6] flags
        push    ds
        push    si
        push    bx
        inc     cs:SimSteps
        lds     si, [bp+2]
t_look:
        mov     bx, [si]                ; BL = opcode, BH = the byte after it
        cmp     bl, 0E4h
        jae     t_high
        cmp     bl, 0CDh                ; INT n
        je      t_int
        cmp     bl, 8Eh                 ; MOV sreg, r/m
        je      t_segload_j
        mov     bh, bl
        and     bh, 0E7h
        cmp     bh, 07h                 ; POP ES/CS/SS/DS
        je      t_segload_j
        cmp     bh, 26h                 ; ES: CS: SS: DS: prefix
        je      t_prefix_j
t_exit:
        pop     bx
        pop     si
        pop     ds
        pop     bp
        iret
t_segload_j:
        jmp     t_segload
t_prefix_j:
        jmp     t_prefix

        ; INT n: do what the CPU would, but leave the trap flag on. The
        ; frame on the stack becomes the INT's own (returning past it) and
        ; a new one below it "returns" into the handler, whose first
        ; instruction is then looked at like any other.
t_int:
        add     word ptr [bp+2], 2
        push    word ptr [bp]           ; saved BP, DS, SI, BX again, lower down
        push    word ptr [bp-2]
        push    word ptr [bp-4]
        push    word ptr [bp-6]
        mov     bl, bh
        xor     bh, bh
        shl     bx, 1
        shl     bx, 1
        xor     si, si
        mov     ds, si
        mov     si, [bx]
        mov     [bp-4], si
        mov     si, [bx+2]
        mov     [bp-2], si
        mov     si, [bp+6]
        and     si, 0FDFFh              ; interrupts off, as INT does
        mov     [bp], si
        pop     bx
        pop     si
        pop     ds
        pop     bp
        add     sp, 2
        jmp     t_enter

t_high:
        je      t_in_imm                ; E4: IN AL, port
        cmp     bl, 0ECh                ; IN AL, DX
        je      t_in_dx
        cmp     bl, 0E6h                ; OUT port, AL
        je      t_out_imm
        cmp     bl, 0EEh                ; OUT DX, AL
        je      t_out_dx
        cmp     bl, 0FBh                ; STI: treated like a segment load,
        je      t_segload               ;  in case it delays the trap too
        jmp     t_exit

t_in_imm:
        mov     bl, bh
        xor     bh, bh                  ; BX = port
        mov     si, 2                   ; SI = instruction length
        jmp     t_in
t_in_dx:
        mov     bx, dx
        mov     si, 1
t_in:
        cmp     bx, 60h
        je      t_in_data
        cmp     bx, 64h
        jne     t_exit
        cmp     cs:SimStat, 0
        je      t_exit                  ; from now on the real status
        dec     cs:SimStat
        in      al, 64h
        or      al, 01h                 ; output buffer full...
        and     al, 0DFh                ; ...with keyboard (not mouse) data
        jmp     t_skip
t_in_data:
        mov     al, cs:SimScan
        jmp     t_skip

t_out_imm:
        mov     bl, bh
        xor     bh, bh
        mov     si, 2
        jmp     t_out
t_out_dx:
        mov     bx, dx
        mov     si, 1
t_out:
        cmp     bx, 20h
        jne     t_out61
        test    al, 18h                 ; OCW2 = an EOI command
        jnz     t_exit
        jmp     t_skip
t_out61:
        cmp     bx, 61h
        jne     t_exit
        test    al, 80h                 ; keyboard acknowledge
        jz      t_exit
t_skip:
        add     [bp+2], si              ; step over it, then look at what
        mov     si, [bp+2]              ; follows: no trap comes in between
        jmp     t_look

t_prefix:
        cmp     byte ptr [si+1], 8Eh    ; a prefixed MOV sreg, mem?
        jne     t_exit
        inc     si
t_segload:
        ; DS:SI -> a segment register load (or STI). Skip over it and any
        ; that follow it to find the instruction that may run unseen.
        mov     bl, [si]
        inc     si
        cmp     bl, 8Eh
        jne     ts_next                 ; POP sreg / STI: one byte
        mov     bl, [si]                ; mod r/m
        inc     si
        cmp     bl, 0C0h
        jae     ts_next                 ; register operand
        cmp     bl, 80h
        jae     ts_disp16
        cmp     bl, 40h
        jae     ts_disp8
        and     bl, 07h
        cmp     bl, 06h                 ; mod 00, r/m 110: direct address
        jne     ts_next
ts_disp16:
        inc     si
ts_disp8:
        inc     si
ts_next:
        mov     bx, [si]
        cmp     bl, 8Eh
        je      t_segload
        mov     bh, bl
        and     bh, 0E7h
        cmp     bh, 07h
        je      t_segload
        cmp     bh, 26h
        jne     ts_check
        cmp     byte ptr [si+1], 8Eh
        jne     t_exit
        inc     si
        jmp     t_segload
ts_check:
        mov     bh, [si+1]
        cmp     bl, 0E4h                ; IN AL, port
        jne     ts_dx
        mov     bl, bh
        xor     bh, bh
        mov     cs:SimPendLen, 2
        jmp     ts_port
ts_dx:
        cmp     bl, 0ECh                ; IN AL, DX
        jne     t_exit
        mov     bx, dx
        mov     cs:SimPendLen, 1
ts_port:
        cmp     bx, 60h
        je      ts_data
        cmp     bx, 64h
        jne     t_exit
        mov     cs:SimPend, 2
        jmp     ts_arm
ts_data:
        mov     cs:SimPend, 1
ts_arm:
        mov     cs:SimPendIP, si
        mov     bx, [bp+4]
        mov     cs:SimPendCS, bx
        xor     bx, bx                  ; the next trap goes to Int01Pend
        mov     ds, bx
        mov     word ptr ds:[1*4], offset Int01Pend
        jmp     t_exit

        ; The last trap saw a segment load followed by an IN. If the IN has
        ; run already (8086), put the simulated value in AL now. If the CPU
        ; trapped before it, t_look deals with it the normal way.
Int01Pend:
        push    bp
        mov     bp, sp
        push    ds
        push    si
        push    bx
        xor     bx, bx
        mov     ds, bx
        mov     word ptr ds:[1*4], offset Int01Sim
        lds     si, [bp+2]
        mov     bx, [bp+4]
        cmp     bx, cs:SimPendCS
        jne     tp_done
        mov     bx, si
        sub     bx, cs:SimPendIP
        cmp     bx, cs:SimPendLen
        jne     tp_done
        cmp     cs:SimPend, 1
        jne     tp_status
        mov     al, cs:SimScan
        jmp     tp_done
tp_status:
        cmp     cs:SimStat, 0
        je      tp_done
        dec     cs:SimStat
        or      al, 01h
        and     al, 0DFh
tp_done:
        jmp     t_look
Int01Sim ENDP


; INT 08h watcher (debug only): on every timer tick, write the interrupted
; CS:IP as "SSSS:OOOO" into video memory, then chain to the old handler.
; When the machine hangs this shows where the CPU is spinning.

        PUBLIC  Int08Watch
        PUBLIC  Old08
        PUBLIC  WatchVideoSeg
        PUBLIC  WatchOffset

Old08           dd      0
WatchVideoSeg   dw      0B800h
WatchOffset     dw      0
hexchars        db      '0123456789ABCDEF'

Int08Watch PROC FAR
        push    bp
        mov     bp, sp                  ; [bp+2] = IP, [bp+4] = CS
        push    ax
        push    bx
        push    cx
        push    dx
        push    di
        push    es
        cld
        mov     es, cs:WatchVideoSeg
        mov     di, cs:WatchOffset
        mov     dx, [bp+4]
        call    puthex16
        mov     ax, 703Ah               ; ':'
        stosw
        mov     dx, [bp+2]
        call    puthex16
        pop     es
        pop     di
        pop     dx
        pop     cx
        pop     bx
        pop     ax
        pop     bp
        jmp     dword ptr cs:Old08
Int08Watch ENDP

; DX = value, ES:DI = screen. Writes 4 hex digits.
puthex16 PROC NEAR
        mov     cx, 4
ph_next:
        push    cx
        mov     cl, 4
        rol     dx, cl
        pop     cx
        mov     bx, dx
        and     bx, 0Fh
        mov     al, cs:hexchars[bx]
        mov     ah, 70h
        stosw
        loop    ph_next
        ret
puthex16 ENDP


; int DosExec( char far *path, void far *paramBlock )
;   DX:AX = path, CX:BX = EXEC parameter block. Returns 0 or a DOS error.
;   EXEC may trash every register but CS:IP, so save it all including SS:SP.

        PUBLIC  DosExec
exec_ss dw      0
exec_sp dw      0

DosExec PROC NEAR
        push    bx
        push    cx
        push    dx
        push    si
        push    di
        push    bp
        push    ds
        push    es
        mov     ds, dx
        mov     dx, ax
        mov     es, cx
        mov     cs:exec_ss, ss
        mov     cs:exec_sp, sp
        mov     ax, 4B00h
        int     21h
exec_back:
        cli
        mov     ss, cs:exec_ss
        mov     sp, cs:exec_sp
        sti
        jc      exec_fail
        xor     ax, ax
exec_fail:
        pop     es
        pop     ds
        pop     bp
        pop     di
        pop     si
        pop     dx
        pop     cx
        pop     bx
        ret
DosExec ENDP


; KillRun - end the running program and everything between it and us.
;
; The C side lists the PSPs to end in KillList: every program that was
; loaded since we ran the command. Each one is ended with DOS's own
; terminate call, so DOS closes its files and frees
; its memory. Before each call the PSP's parent is set to us and its
; terminate address to kill_next, so DOS hands control back here, on the
; stack we had when we called EXEC, rather than to the dying parent. After
; the last one this looks to DosExec like EXEC coming back.
;
; Called from inside a hook and never returns there: the hook stack is
; simply dropped.

        PUBLIC  KillRun
        PUBLIC  KillList
        PUBLIC  KillCount
        PUBLIC  KillPsp

KillList    dw  16 dup(0)
KillCount   dw  0
KillIdx     dw  0
KillPsp     dw  0               ; our own PSP

KillRun PROC NEAR
        mov     cs:KillIdx, 0
kill_next:
        mov     bx, cs:KillIdx
        cmp     bx, cs:KillCount
        jae     kill_done
        inc     cs:KillIdx
        shl     bx, 1
        mov     bx, cs:KillList[bx]
        mov     es, bx
        mov     word ptr es:[0Ah], offset kill_next
        mov     es:[0Ch], cs
        mov     ax, cs:KillPsp
        mov     es:[16h], ax
        mov     ah, 50h                 ; make it the current process...
        int     21h
        mov     ax, 4CFFh               ; ...and end it
        int     21h
kill_done:
        mov     ax, DGROUP
        mov     ds, ax
        mov     in_hook, 0
        clc
        jmp     exec_back
KillRun ENDP

_TEXT   ENDS
        END
